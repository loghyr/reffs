/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_birth_counter.h"

static const uint8_t counter_magic[8] = {
	'R', '4', 'B', 'C', 'N', 'T', 'R', '1'
};
static const uint8_t counter_domain[] = "REFFS-V4-ROCKSDB-BIRTH-COUNTER";

static int counter_digest(const uint8_t bytes[64], uint8_t digest[32])
{
	uint8_t input[sizeof(counter_domain) + 64];

	memcpy(input, counter_domain, sizeof(counter_domain));
	memcpy(input + sizeof(counter_domain), bytes, 64);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

static int valid_store_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

int reffs_v4_rocksdb_birth_counter_encode(
	const struct reffs_v4_rocksdb_birth_counter *record,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN] = { 0 };
	int ret;

	if (!record || !out || !valid_store_id(record->store_id))
		return -EINVAL;
	memcpy(bytes, counter_magic, sizeof(counter_magic));
	bytes[9] = 4;
	bytes[15] = REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN;
	memcpy(bytes + 16, record->store_id, 16);
	for (unsigned int i = 0; i < 8; i++)
		bytes[32 + i] = (uint8_t)(record->high_water >> (56 - i * 8));
	ret = counter_digest(bytes, bytes + 64);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_birth_counter_decode(const uint8_t *bytes,
	size_t length, struct reffs_v4_rocksdb_birth_counter *record)
{
	struct reffs_v4_rocksdb_birth_counter staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN)
		return -EINVAL;
	if (memcmp(bytes, counter_magic, sizeof(counter_magic)) ||
	    bytes[8] || bytes[9] != 4 || bytes[10] || bytes[11] ||
	    bytes[12] || bytes[13] || bytes[14] ||
	    bytes[15] != REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN)
		return -EBADMSG;
	for (unsigned int i = 40; i < 64; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = counter_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 64, sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	if (!valid_store_id(staged.store_id))
		return -EBADMSG;
	for (unsigned int i = 0; i < 8; i++)
		staged.high_water = staged.high_water << 8 | bytes[32 + i];
	*record = staged;
	return 0;
}
