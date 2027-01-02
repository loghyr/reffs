/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_binding.h"

static const uint8_t binding_magic[8] = {
	'R', '4', 'N', 'S', 'B', 'I', 'N', 'D'
};
static const uint8_t binding_domain[] = "REFFS-V4-ROCKSDB-NAMESPACE";
static const uint8_t sb_magic[8] = { 'R', '4', 'S', 'B', 'B', 'I', 'N', 'D' };
static const uint8_t sb_domain[] = "REFFS-V4-ROCKSDB-SUPERBLOCK";

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t combined = 0;

	for (unsigned int i = 0; i < 16; i++)
		combined |= id[i];
	return combined != 0;
}

static bool binding_valid(const struct reffs_v4_rocksdb_binding *record)
{
	return nonzero_id(record->store_id) && nonzero_id(record->state_id) &&
	       nonzero_id(record->root_sb_id) && record->revision &&
	       record->boot_incarnation &&
	       (record->phase == REFFS_V4_ROCKSDB_PREPARING ||
		record->phase == REFFS_V4_ROCKSDB_ENABLED);
}

static bool sb_binding_valid(const struct reffs_v4_rocksdb_sb_binding *record)
{
	return nonzero_id(record->store_id) && nonzero_id(record->state_id) &&
	       nonzero_id(record->sb_uuid) &&
	       nonzero_id(record->selected_root_id) && record->sb_id &&
	       record->revision;
}

static void put_u16(uint8_t *dst, uint16_t value)
{
	dst[0] = (uint8_t)(value >> 8);
	dst[1] = (uint8_t)value;
}

static void put_u32(uint8_t *dst, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		dst[i] = (uint8_t)(value >> (24 - i * 8));
}

static void put_u64(uint8_t *dst, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		dst[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint16_t get_u16(const uint8_t *src)
{
	return (uint16_t)((uint16_t)src[0] << 8 | src[1]);
}

static uint32_t get_u32(const uint8_t *src)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = value << 8 | src[i];
	return value;
}

static uint64_t get_u64(const uint8_t *src)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | src[i];
	return value;
}

static int binding_digest(const uint8_t bytes[96], uint8_t digest[32])
{
	uint8_t input[sizeof(binding_domain) + 96];

	memcpy(input, binding_domain, sizeof(binding_domain));
	memcpy(input + sizeof(binding_domain), bytes, 96);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

static int sb_binding_digest(const uint8_t bytes[128], uint8_t digest[32])
{
	uint8_t input[sizeof(sb_domain) + 128];

	memcpy(input, sb_domain, sizeof(sb_domain));
	memcpy(input + sizeof(sb_domain), bytes, 128);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_rocksdb_binding_encode(
	const struct reffs_v4_rocksdb_binding *record,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN] = { 0 };
	int ret;

	if (!record || !out || !binding_valid(record))
		return -EINVAL;
	memcpy(bytes, binding_magic, sizeof(binding_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, record->phase);
	put_u32(bytes + 12, REFFS_V4_ROCKSDB_BINDING_LEN);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->state_id, 16);
	memcpy(bytes + 48, record->root_sb_id, 16);
	put_u64(bytes + 64, record->revision);
	put_u64(bytes + 72, record->boot_incarnation);
	ret = binding_digest(bytes, bytes + 96);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_binding_decode(const uint8_t *bytes, size_t length,
				    struct reffs_v4_rocksdb_binding *record)
{
	struct reffs_v4_rocksdb_binding decoded = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_BINDING_LEN)
		return -EINVAL;
	if (memcmp(bytes, binding_magic, sizeof(binding_magic)) ||
	    get_u16(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != REFFS_V4_ROCKSDB_BINDING_LEN)
		return -EBADMSG;
	for (unsigned int i = 80; i < 96; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = binding_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 96, sizeof(digest)))
		return -EBADMSG;
	memcpy(decoded.store_id, bytes + 16, 16);
	memcpy(decoded.state_id, bytes + 32, 16);
	memcpy(decoded.root_sb_id, bytes + 48, 16);
	decoded.revision = get_u64(bytes + 64);
	decoded.boot_incarnation = get_u64(bytes + 72);
	decoded.phase = get_u16(bytes + 10);
	if (!binding_valid(&decoded))
		return -EBADMSG;
	*record = decoded;
	return 0;
}

int reffs_v4_rocksdb_sb_binding_encode(
	const struct reffs_v4_rocksdb_sb_binding *record,
	uint8_t out[REFFS_V4_ROCKSDB_SB_BINDING_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN] = { 0 };
	int ret;

	if (!record || !out || !sb_binding_valid(record))
		return -EINVAL;
	memcpy(bytes, sb_magic, sizeof(sb_magic));
	put_u16(bytes + 8, 4);
	put_u32(bytes + 12, REFFS_V4_ROCKSDB_SB_BINDING_LEN);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->state_id, 16);
	memcpy(bytes + 48, record->sb_uuid, 16);
	put_u64(bytes + 64, record->sb_id);
	put_u64(bytes + 72, record->revision);
	memcpy(bytes + 80, record->selected_root_id, 16);
	ret = sb_binding_digest(bytes, bytes + 128);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_sb_binding_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_sb_binding *record)
{
	struct reffs_v4_rocksdb_sb_binding decoded = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_SB_BINDING_LEN)
		return -EINVAL;
	if (memcmp(bytes, sb_magic, sizeof(sb_magic)) ||
	    get_u16(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != REFFS_V4_ROCKSDB_SB_BINDING_LEN)
		return -EBADMSG;
	for (unsigned int i = 10; i < 12; i++)
		reserved |= bytes[i];
	for (unsigned int i = 96; i < 128; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = sb_binding_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 128, sizeof(digest)))
		return -EBADMSG;
	memcpy(decoded.store_id, bytes + 16, 16);
	memcpy(decoded.state_id, bytes + 32, 16);
	memcpy(decoded.sb_uuid, bytes + 48, 16);
	decoded.sb_id = get_u64(bytes + 64);
	decoded.revision = get_u64(bytes + 72);
	memcpy(decoded.selected_root_id, bytes + 80, 16);
	if (!sb_binding_valid(&decoded))
		return -EBADMSG;
	*record = decoded;
	return 0;
}

int reffs_v4_rocksdb_sb_binding_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16])
{
	if (!namespace_record || !sb_record || !expected_sb_id ||
	    !expected_sb_uuid || !nonzero_id(expected_sb_uuid) ||
	    !binding_valid(namespace_record) || !sb_binding_valid(sb_record))
		return -EINVAL;
	if (memcmp(namespace_record->store_id, sb_record->store_id, 16) ||
	    memcmp(namespace_record->state_id, sb_record->state_id, 16) ||
	    namespace_record->revision != sb_record->revision ||
	    expected_sb_id != sb_record->sb_id ||
	    memcmp(expected_sb_uuid, sb_record->sb_uuid, 16) ||
	    (sb_record->sb_id == 1 &&
	     memcmp(namespace_record->root_sb_id, sb_record->sb_uuid, 16)))
		return -EBADMSG;
	return 0;
}

int reffs_v4_rocksdb_sb_binding_set_check(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *records, size_t record_count,
	const struct reffs_v4_rocksdb_expected_sb *expected,
	size_t expected_count)
{
	bool root_expected = false;

	if (!namespace_record || !records || !expected ||
	    !binding_valid(namespace_record) || !expected_count ||
	    expected_count > REFFS_V4_ROCKSDB_MAX_SUPERBLOCKS ||
	    record_count > REFFS_V4_ROCKSDB_MAX_SUPERBLOCKS)
		return -EINVAL;
	if (record_count != expected_count)
		return -EBADMSG;
	for (size_t i = 0; i < expected_count; i++) {
		size_t found = 0;
		int ret;

		if (!expected[i].sb_id || !nonzero_id(expected[i].sb_uuid))
			return -EINVAL;
		if (expected[i].sb_id == 1)
			root_expected = true;
		for (size_t j = 0; j < i; j++) {
			if (expected[i].sb_id == expected[j].sb_id ||
			    !memcmp(expected[i].sb_uuid, expected[j].sb_uuid,
				    16))
				return -EINVAL;
		}
		for (size_t j = 0; j < record_count; j++) {
			if (records[j].sb_id != expected[i].sb_id)
				continue;
			found++;
			ret = reffs_v4_rocksdb_sb_binding_join(
				namespace_record, &records[j],
				expected[i].sb_id, expected[i].sb_uuid);
			if (ret)
				return -EBADMSG;
		}
		if (found != 1)
			return -EBADMSG;
	}
	return root_expected ? 0 : -EINVAL;
}

int reffs_v4_rocksdb_snapshot_validate(
	const uint8_t *namespace_bytes, size_t namespace_length,
	const struct reffs_v4_rocksdb_record_slice *sb_bytes, size_t sb_count,
	const struct reffs_v4_rocksdb_expected_sb *expected,
	size_t expected_count, struct reffs_v4_rocksdb_binding *result)
{
	struct reffs_v4_rocksdb_sb_binding *records;
	struct reffs_v4_rocksdb_binding decoded;
	int ret;

	if (!namespace_bytes || !sb_bytes || !expected || !result ||
	    !sb_count || sb_count > REFFS_V4_ROCKSDB_MAX_SUPERBLOCKS ||
	    !expected_count ||
	    expected_count > REFFS_V4_ROCKSDB_MAX_SUPERBLOCKS)
		return -EINVAL;
	ret = reffs_v4_rocksdb_binding_decode(namespace_bytes, namespace_length,
					      &decoded);
	if (ret)
		return ret;
	if (sb_count != expected_count)
		return -EBADMSG;
	records = calloc(sb_count, sizeof(*records));
	if (!records)
		return -ENOMEM;
	for (size_t i = 0; i < sb_count; i++) {
		ret = reffs_v4_rocksdb_sb_binding_decode(
			sb_bytes[i].bytes, sb_bytes[i].length, &records[i]);
		if (ret)
			goto out;
	}
	ret = reffs_v4_rocksdb_sb_binding_set_check(&decoded, records, sb_count,
						    expected, expected_count);
	if (!ret)
		*result = decoded;
out:
	free(records);
	return ret;
}

int reffs_v4_rocksdb_inode_identity_check(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_file_id[16],
	const struct reffs_v4_inode_record *inode)
{
	int ret;

	if (!inode || !expected_inode_no || !expected_file_id ||
	    !nonzero_id(expected_file_id))
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_join(
		namespace_record, sb_record, expected_sb_id, expected_sb_uuid);
	if (ret)
		return ret;
	if (!inode->inode_no || !inode->revision ||
	    !nonzero_id(inode->file_id) ||
	    (inode->phase != REFFS_V4_INODE_PREPARING &&
	     inode->phase != REFFS_V4_INODE_ENABLED) ||
	    memcmp(inode->store_id, namespace_record->store_id, 16) ||
	    memcmp(inode->super_id, sb_record->sb_uuid, 16) ||
	    memcmp(inode->file_id, expected_file_id, 16) ||
	    inode->inode_no != expected_inode_no)
		return -EBADMSG;
	return 0;
}
