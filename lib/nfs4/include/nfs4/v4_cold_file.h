/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_COLD_FILE_H
#define _REFFS_NFS4_V4_COLD_FILE_H

#include "nfs4/v4_cold_select.h"

/* Read-only provider for the experimental obj-<sha256> filename used by
 * private fixtures. Caller owns and serializes the directory descriptor;
 * this provider neither creates nor selects a production root. */
struct reffs_v4_cold_file_context {
	int dirfd;
};

int reffs_v4_cold_file_fetch(void *context, uint64_t index,
			     uint64_t generation_id, const uint8_t digest[32],
			     const uint8_t **bytes, size_t *length);
void reffs_v4_cold_file_release(void *context, const uint8_t *bytes,
				 size_t length);

#endif
