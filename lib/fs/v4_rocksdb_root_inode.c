/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_root_inode.h"

static const uint8_t root_magic[8] = { 'R', '4', 'R', 'O', 'O', 'T', 'I', '1' };
static const uint8_t root_domain[] = "REFFS-V4-ROCKSDB-ROOT-INODE";

static void put_u16(uint8_t *out, uint16_t value)
{
	out[0] = (uint8_t)(value >> 8);
	out[1] = (uint8_t)value;
}

static void put_u32(uint8_t *out, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		out[i] = (uint8_t)(value >> (24 - i * 8));
}

static void put_u64(uint8_t *out, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		out[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint16_t get_u16(const uint8_t *bytes)
{
	return ((uint16_t)bytes[0] << 8) | bytes[1];
}

static uint32_t get_u32(const uint8_t *bytes)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = value << 8 | bytes[i];
	return value;
}

static uint64_t get_u64(const uint8_t *bytes)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | bytes[i];
	return value;
}

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool valid_root(const struct reffs_v4_rocksdb_root_inode *root)
{
	return nonzero_id(root->store_id) && nonzero_id(root->sb_uuid) &&
	       nonzero_id(root->birth_id) && root->inode_no && root->revision &&
	       root->mode <= UINT16_MAX && (root->mode & S_IFMT) == S_IFDIR &&
	       root->nlink >= 2 &&
	       (root->phase == REFFS_V4_ROCKSDB_ROOT_PREPARING ||
		root->phase == REFFS_V4_ROCKSDB_ROOT_ENABLED);
}

static int root_digest(const uint8_t bytes[112], uint8_t digest[32])
{
	uint8_t input[sizeof(root_domain) + 112];

	memcpy(input, root_domain, sizeof(root_domain));
	memcpy(input + sizeof(root_domain), bytes, 112);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_rocksdb_root_inode_encode(
	const struct reffs_v4_rocksdb_root_inode *root,
	uint8_t out[REFFS_V4_ROCKSDB_ROOT_INODE_LEN])
{
	uint8_t bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN] = { 0 };
	int ret;

	if (!root || !out || !valid_root(root))
		return -EINVAL;
	memcpy(bytes, root_magic, sizeof(root_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, root->phase);
	put_u32(bytes + 12, sizeof(bytes));
	memcpy(bytes + 16, root->store_id, 16);
	memcpy(bytes + 32, root->sb_uuid, 16);
	memcpy(bytes + 48, root->birth_id, 16);
	put_u64(bytes + 64, root->inode_no);
	put_u64(bytes + 72, root->inode_no);
	put_u64(bytes + 80, root->revision);
	put_u32(bytes + 88, root->mode);
	put_u32(bytes + 92, root->nlink);
	ret = root_digest(bytes, bytes + 112);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_rocksdb_root_inode_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_root_inode *record)
{
	struct reffs_v4_rocksdb_root_inode staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length != REFFS_V4_ROCKSDB_ROOT_INODE_LEN)
		return -EINVAL;
	if (memcmp(bytes, root_magic, sizeof(root_magic)) ||
	    get_u16(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != sizeof(digest) + 112 ||
	    get_u64(bytes + 64) != get_u64(bytes + 72))
		return -EBADMSG;
	for (unsigned int i = 96; i < 112; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = root_digest(bytes, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 112, sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	memcpy(staged.sb_uuid, bytes + 32, 16);
	memcpy(staged.birth_id, bytes + 48, 16);
	staged.inode_no = get_u64(bytes + 64);
	staged.revision = get_u64(bytes + 80);
	staged.mode = get_u32(bytes + 88);
	staged.nlink = get_u32(bytes + 92);
	staged.phase = get_u16(bytes + 10);
	if (!valid_root(&staged))
		return -EBADMSG;
	*record = staged;
	return 0;
}

int reffs_v4_rocksdb_root_inode_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *parent_index,
	const struct reffs_v4_rocksdb_root_inode *root)
{
	int ret;

	if (!parent_index || !root)
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_join(namespace_record, sb_record,
					       parent_index->sb_id,
					       parent_index->sb_uuid);
	if (ret)
		return ret;
	if (!valid_root(root) ||
	    parent_index->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    !parent_index->allocation_serial ||
	    root->phase != REFFS_V4_ROCKSDB_ROOT_ENABLED ||
	    memcmp(parent_index->store_id, namespace_record->store_id, 16) ||
	    memcmp(parent_index->birth_id, sb_record->selected_root_id, 16) ||
	    memcmp(root->store_id, namespace_record->store_id, 16) ||
	    memcmp(root->sb_uuid, sb_record->sb_uuid, 16) ||
	    memcmp(root->birth_id, parent_index->birth_id, 16) ||
	    root->inode_no != parent_index->inode_no)
		return -EBADMSG;
	return 0;
}
