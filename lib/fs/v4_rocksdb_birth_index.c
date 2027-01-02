/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_birth_index.h"

static const uint8_t index_magic[8] = { 'R', '4', 'B', 'I', 'N', 'D', 'X', '1' };
static const uint8_t index_domain[] = "REFFS-V4-ROCKSDB-BIRTH-INDEX";
static const uint8_t index_key_prefix[] = "v4birth-id:";

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool valid_record(const struct reffs_v4_rocksdb_birth_index *record)
{
	return nonzero_id(record->store_id) && nonzero_id(record->sb_uuid) &&
	       nonzero_id(record->birth_id) && record->sb_id &&
	       record->inode_no && record->allocation_serial &&
	       (record->phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
		record->phase == REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
		record->phase == REFFS_V4_ROCKSDB_BIRTH_TOMBSTONED);
}

static void put_u64(uint8_t *dst, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		dst[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint64_t get_u64(const uint8_t *src)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | src[i];
	return value;
}

static int index_digest(const uint8_t bytes[96], uint8_t digest[32])
{
	uint8_t input[sizeof(index_domain) + 96];

	memcpy(input, index_domain, sizeof(index_domain));
	memcpy(input + sizeof(index_domain), bytes, 96);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_rocksdb_birth_index_key_encode(
	const uint8_t birth_id[16],
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN])
{
	uint8_t staged[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];

	if (!birth_id || !out || !nonzero_id(birth_id))
		return -EINVAL;
	memcpy(staged, index_key_prefix, sizeof(index_key_prefix) - 1);
	memcpy(staged + sizeof(index_key_prefix) - 1, birth_id, 16);
	memcpy(out, staged, sizeof(staged));
	return 0;
}

int reffs_v4_rocksdb_birth_index_key_decode(const uint8_t *key, size_t length,
					    uint8_t birth_id[16])
{
	const uint8_t *id;

	if (!key || !birth_id || length != REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN)
		return -EINVAL;
	if (memcmp(key, index_key_prefix, sizeof(index_key_prefix) - 1))
		return -EBADMSG;
	id = key + sizeof(index_key_prefix) - 1;
	if (!nonzero_id(id))
		return -EBADMSG;
	memcpy(birth_id, id, 16);
	return 0;
}

int reffs_v4_rocksdb_birth_index_encode(
	const struct reffs_v4_rocksdb_birth_index *record,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN] = { 0 };
	int ret;

	if (!record || !out || !valid_record(record))
		return -EINVAL;
	memcpy(bytes, index_magic, sizeof(index_magic));
	bytes[9] = 4;
	bytes[11] = record->phase;
	bytes[15] = REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN;
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->sb_uuid, 16);
	memcpy(bytes + 48, record->birth_id, 16);
	put_u64(bytes + 64, record->sb_id);
	put_u64(bytes + 72, record->inode_no);
	put_u64(bytes + 80, record->allocation_serial);
	ret = index_digest(bytes, bytes + 96);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_birth_index_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_birth_index *record)
{
	struct reffs_v4_rocksdb_birth_index staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN)
		return -EINVAL;
	if (memcmp(bytes, index_magic, sizeof(index_magic)) || bytes[8] ||
	    bytes[9] != 4 || bytes[10] || bytes[12] || bytes[13] || bytes[14] ||
	    bytes[15] != REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN)
		return -EBADMSG;
	for (unsigned int i = 88; i < 96; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = index_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 96, sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	memcpy(staged.sb_uuid, bytes + 32, 16);
	memcpy(staged.birth_id, bytes + 48, 16);
	staged.sb_id = get_u64(bytes + 64);
	staged.inode_no = get_u64(bytes + 72);
	staged.allocation_serial = get_u64(bytes + 80);
	staged.phase = bytes[11];
	if (!valid_record(&staged))
		return -EBADMSG;
	*record = staged;
	return 0;
}

int reffs_v4_rocksdb_birth_index_identity_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	const uint8_t *index_key, size_t index_key_length,
	const struct reffs_v4_rocksdb_birth_index *index,
	const struct reffs_v4_rocksdb_birth *birth)
{
	uint8_t key_birth_id[16];
	int ret;

	if (!index_key || !index || !birth)
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_join(
		namespace_record, sb_record, expected_sb_id, expected_sb_uuid);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_key_decode(
		index_key, index_key_length, key_birth_id);
	if (ret)
		return -EBADMSG;
	if (!valid_record(index) ||
	    memcmp(index->store_id, namespace_record->store_id, 16) ||
	    memcmp(index->sb_uuid, expected_sb_uuid, 16) ||
	    memcmp(index->birth_id, key_birth_id, 16) ||
	    index->sb_id != expected_sb_id ||
	    index->inode_no != birth->inode_no)
		return -EBADMSG;
	return reffs_v4_rocksdb_birth_join(namespace_record, sb_record,
					   expected_sb_id, expected_sb_uuid,
					   index->inode_no, index->birth_id,
					   birth);
}
