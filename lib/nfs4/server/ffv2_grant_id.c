/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <openssl/rand.h>

#include "nfs4/ffv2_grant_id.h"

static pthread_mutex_t grant_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint8_t grant_prefix[4];
static uint64_t grant_counter = 1;
static bool grant_initialized;

static bool special_other(const char other[NFS4_OTHER_SIZE])
{
	uint8_t any = 0, not_ones = 0;
	for (unsigned i = 0; i < NFS4_OTHER_SIZE; i++) {
		any |= (uint8_t)other[i];
		not_ones |= (uint8_t)other[i] ^ 0xff;
	}
	return !any || !not_ones;
}

int ffv2_grant_stateid_next(const stateid4 *layout_stateid, stateid4 *out)
{
	if (!layout_stateid || !out || special_other(layout_stateid->other))
		return -EINVAL;
	if (pthread_mutex_lock(&grant_mutex))
		return -EIO;
	if (!grant_initialized) {
		if (RAND_bytes(grant_prefix, sizeof(grant_prefix)) != 1) {
			pthread_mutex_unlock(&grant_mutex);
			return -EIO;
		}
		grant_initialized = true;
	}
	stateid4 candidate = { .seqid = 0 };
	memcpy(candidate.other, grant_prefix, sizeof(grant_prefix));
	for (;;) {
		if (grant_counter == UINT64_MAX) {
			pthread_mutex_unlock(&grant_mutex);
			return -ENOSPC;
		}
		uint64_t serial = grant_counter++;
		for (unsigned i = 0; i < 8; i++)
			candidate.other[4 + i] =
				(char)(serial >> (56 - 8 * i));
		if (!special_other(candidate.other) &&
		    memcmp(candidate.other, layout_stateid->other,
			   NFS4_OTHER_SIZE))
			break;
	}
	*out = candidate;
	pthread_mutex_unlock(&grant_mutex);
	return 0;
}
