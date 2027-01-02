/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_birth.h"

static const uint8_t birth_magic[8] = { 'R', '4', 'B', 'I', 'R', 'T', 'H', '1' };
static const uint8_t birth_domain[] = "REFFS-V4-ROCKSDB-BIRTH";
static const uint8_t birth_key_prefix[8] = { 'v', '4', 'b', 'i',
					     'r', 't', 'h', ':' };

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool birth_valid(const struct reffs_v4_rocksdb_birth *record)
{
	return nonzero_id(record->store_id) && nonzero_id(record->sb_uuid) &&
	       nonzero_id(record->birth_id) && record->sb_id &&
	       record->inode_no && record->revision &&
	       (record->phase == REFFS_V4_ROCKSDB_BIRTH_PREPARING ||
		record->phase == REFFS_V4_ROCKSDB_BIRTH_ENABLED);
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

static int birth_digest(const uint8_t bytes[96], uint8_t digest[32])
{
	uint8_t input[sizeof(birth_domain) + 96];

	memcpy(input, birth_domain, sizeof(birth_domain));
	memcpy(input + sizeof(birth_domain), bytes, 96);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_rocksdb_birth_encode(const struct reffs_v4_rocksdb_birth *record,
				  uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN] = { 0 };
	int ret;

	if (!record || !out || !birth_valid(record))
		return -EINVAL;
	memcpy(bytes, birth_magic, sizeof(birth_magic));
	bytes[9] = 4;
	bytes[11] = record->phase;
	bytes[15] = REFFS_V4_ROCKSDB_BIRTH_LEN;
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->sb_uuid, 16);
	memcpy(bytes + 48, record->birth_id, 16);
	put_u64(bytes + 64, record->sb_id);
	put_u64(bytes + 72, record->inode_no);
	put_u64(bytes + 80, record->revision);
	ret = birth_digest(bytes, bytes + 96);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_birth_decode(const uint8_t *bytes, size_t length,
				  struct reffs_v4_rocksdb_birth *record)
{
	struct reffs_v4_rocksdb_birth staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_BIRTH_LEN)
		return -EINVAL;
	if (memcmp(bytes, birth_magic, sizeof(birth_magic)) || bytes[8] ||
	    bytes[9] != 4 || bytes[10] || bytes[12] || bytes[13] || bytes[14] ||
	    bytes[15] != REFFS_V4_ROCKSDB_BIRTH_LEN)
		return -EBADMSG;
	for (unsigned int i = 88; i < 96; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = birth_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 96, sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	memcpy(staged.sb_uuid, bytes + 32, 16);
	memcpy(staged.birth_id, bytes + 48, 16);
	staged.sb_id = get_u64(bytes + 64);
	staged.inode_no = get_u64(bytes + 72);
	staged.revision = get_u64(bytes + 80);
	staged.phase = bytes[11];
	if (!birth_valid(&staged))
		return -EBADMSG;
	*record = staged;
	return 0;
}

int reffs_v4_rocksdb_birth_key_encode(
	uint64_t inode_no, uint8_t out[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN])
{
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];

	if (!inode_no || !out)
		return -EINVAL;
	memcpy(key, birth_key_prefix, sizeof(birth_key_prefix));
	put_u64(key + sizeof(birth_key_prefix), inode_no);
	memcpy(out, key, sizeof(key));
	return 0;
}

int reffs_v4_rocksdb_birth_key_decode(const uint8_t *key, size_t length,
				      uint64_t *inode_no)
{
	uint64_t staged;

	if (!key || !inode_no || length != REFFS_V4_ROCKSDB_BIRTH_KEY_LEN)
		return -EINVAL;
	if (memcmp(key, birth_key_prefix, sizeof(birth_key_prefix)))
		return -EBADMSG;
	staged = get_u64(key + sizeof(birth_key_prefix));
	if (!staged)
		return -EBADMSG;
	*inode_no = staged;
	return 0;
}

int reffs_v4_rocksdb_birth_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_birth_id[16],
	const struct reffs_v4_rocksdb_birth *birth)
{
	int ret;

	if (!birth || !expected_inode_no || !expected_birth_id ||
	    !nonzero_id(expected_birth_id))
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_join(
		namespace_record, sb_record, expected_sb_id, expected_sb_uuid);
	if (ret)
		return ret;
	if (!birth_valid(birth) ||
	    memcmp(birth->store_id, namespace_record->store_id, 16) ||
	    memcmp(birth->sb_uuid, sb_record->sb_uuid, 16) ||
	    memcmp(birth->birth_id, expected_birth_id, 16) ||
	    birth->sb_id != expected_sb_id ||
	    birth->inode_no != expected_inode_no)
		return -EBADMSG;
	return 0;
}

int reffs_v4_rocksdb_birth_regular_file_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_birth_id[16],
	const struct reffs_v4_rocksdb_birth *birth,
	const struct reffs_v4_inode_record *inode)
{
	int ret;

	ret = reffs_v4_rocksdb_birth_join(namespace_record, sb_record,
					  expected_sb_id, expected_sb_uuid,
					  expected_inode_no, expected_birth_id,
					  birth);
	if (ret)
		return ret;
	return reffs_v4_rocksdb_inode_identity_check(
		namespace_record, sb_record, expected_sb_id, expected_sb_uuid,
		expected_inode_no, expected_birth_id, inode);
}

static int compare_birth_ids(const void *left, const void *right)
{
	return memcmp(left, right, 16);
}

int reffs_v4_rocksdb_birth_snapshot_check(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_root_inode_no,
	const struct reffs_v4_rocksdb_expected_birth *expected,
	size_t expected_count,
	const struct reffs_v4_rocksdb_birth_slice *observed,
	size_t observed_count, size_t max_records, size_t *checked_count)
{
	uint8_t (*ids)[16];
	bool root_seen = false;
	int ret;

	if (!expected_root_inode_no || !expected || !observed ||
	    !checked_count || !max_records || !expected_count)
		return -EINVAL;
	if (expected_count > max_records || observed_count > max_records ||
	    expected_count > SIZE_MAX / sizeof(*ids))
		return -E2BIG;
	if (expected_count != observed_count)
		return -EBADMSG;
	ret = reffs_v4_rocksdb_sb_binding_join(
		namespace_record, sb_record, expected_sb_id, expected_sb_uuid);
	if (ret)
		return ret;
	ids = malloc(expected_count * sizeof(*ids));
	if (!ids)
		return -ENOMEM;
	for (size_t i = 0; i < expected_count; i++) {
		if (!expected[i].inode_no ||
		    !nonzero_id(expected[i].birth_id) ||
		    (i && expected[i].inode_no <= expected[i - 1].inode_no)) {
			ret = -EINVAL;
			goto out;
		}
		if (expected[i].inode_no == expected_root_inode_no)
			root_seen = true;
		memcpy(ids[i], expected[i].birth_id, 16);
	}
	if (!root_seen) {
		ret = -EINVAL;
		goto out;
	}
	qsort(ids, expected_count, sizeof(*ids), compare_birth_ids);
	for (size_t i = 1; i < expected_count; i++) {
		if (!memcmp(ids[i], ids[i - 1], 16)) {
			ret = -EINVAL;
			goto out;
		}
	}
	for (size_t i = 0; i < observed_count; i++) {
		struct reffs_v4_rocksdb_birth birth;
		uint64_t key_inode_no;

		ret = reffs_v4_rocksdb_birth_key_decode(
			observed[i].key, observed[i].key_length, &key_inode_no);
		if (ret) {
			ret = -EBADMSG;
			goto out;
		}
		if (key_inode_no != expected[i].inode_no) {
			ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_rocksdb_birth_decode(
			observed[i].value, observed[i].value_length, &birth);
		if (ret) {
			if (ret == -EINVAL)
				ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_rocksdb_birth_join(namespace_record, sb_record,
						  expected_sb_id,
						  expected_sb_uuid,
						  expected[i].inode_no,
						  expected[i].birth_id, &birth);
		if (ret)
			goto out;
	}
	*checked_count = observed_count;
	ret = 0;
out:
	free(ids);
	return ret;
}
