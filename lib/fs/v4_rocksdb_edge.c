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

#include "reffs/v4_rocksdb_edge.h"

static const uint8_t edge_magic[8] = { 'R', '4', 'D', 'E', 'D', 'G', 'E', '1' };
static const uint8_t edge_domain[] = "REFFS-V4-ROCKSDB-EDGE";
static const uint8_t edge_prefix[] = "v4edge:";

static void put_u16(uint8_t *out, uint16_t value)
{
	out[0] = (uint8_t)(value >> 8);
	out[1] = (uint8_t)value;
}

static void put_u32(uint8_t *out, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		out[i] = (uint8_t)(value >> (24 - 8 * i));
}

static void put_u64(uint8_t *out, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		out[i] = (uint8_t)(value >> (56 - 8 * i));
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

static bool valid_name(const struct reffs_v4_rocksdb_edge *edge)
{
	if (!edge->name_len ||
	    edge->name_len > REFFS_V4_ROCKSDB_EDGE_MAX_NAME ||
	    (edge->name_len == 1 && edge->name[0] == '.') ||
	    (edge->name_len == 2 && edge->name[0] == '.' &&
	     edge->name[1] == '.'))
		return false;
	for (unsigned int i = 0; i < edge->name_len; i++)
		if (!edge->name[i] || edge->name[i] == '/')
			return false;
	return true;
}

static bool valid_edge(const struct reffs_v4_rocksdb_edge *edge)
{
	return nonzero_id(edge->store_id) && nonzero_id(edge->sb_uuid) &&
	       nonzero_id(edge->parent_birth_id) &&
	       nonzero_id(edge->child_birth_id) &&
	       memcmp(edge->parent_birth_id, edge->child_birth_id, 16) &&
	       edge->parent_inode_no && edge->child_inode_no &&
	       edge->parent_inode_no != edge->child_inode_no &&
	       edge->cookie >= 4 && valid_name(edge) &&
	       (edge->phase == REFFS_V4_ROCKSDB_EDGE_PREPARING ||
		edge->phase == REFFS_V4_ROCKSDB_EDGE_ENABLED);
}

int reffs_v4_rocksdb_edge_key_encode(const uint8_t parent_birth_id[16],
				     uint64_t cookie,
				     uint8_t out[REFFS_V4_ROCKSDB_EDGE_KEY_LEN])
{
	uint8_t staged[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];

	if (!parent_birth_id || !out || !nonzero_id(parent_birth_id) ||
	    cookie < 4)
		return -EINVAL;
	memcpy(staged, edge_prefix, sizeof(edge_prefix) - 1);
	memcpy(staged + 7, parent_birth_id, 16);
	put_u64(staged + 23, cookie);
	memcpy(out, staged, sizeof(staged));
	return 0;
}

int reffs_v4_rocksdb_edge_key_decode(const uint8_t *key, size_t length,
				     uint8_t parent_birth_id[16],
				     uint64_t *cookie)
{
	uint64_t staged_cookie;

	if (!key || !parent_birth_id || !cookie ||
	    length != REFFS_V4_ROCKSDB_EDGE_KEY_LEN)
		return -EINVAL;
	if (memcmp(key, edge_prefix, sizeof(edge_prefix) - 1) ||
	    !nonzero_id(key + 7))
		return -EBADMSG;
	staged_cookie = get_u64(key + 23);
	if (staged_cookie < 4)
		return -EBADMSG;
	memcpy(parent_birth_id, key + 7, 16);
	*cookie = staged_cookie;
	return 0;
}

static int edge_digest(const uint8_t *bytes, size_t prefix_length,
		       uint8_t digest[32])
{
	uint8_t input[sizeof(edge_domain) + REFFS_V4_ROCKSDB_EDGE_MAX_LEN - 32];

	memcpy(input, edge_domain, sizeof(edge_domain));
	memcpy(input + sizeof(edge_domain), bytes, prefix_length);
	return SHA256(input, sizeof(edge_domain) + prefix_length, digest) ?
		       0 :
		       -EIO;
}

int reffs_v4_rocksdb_edge_encode(const struct reffs_v4_rocksdb_edge *record,
				 uint8_t *out, size_t capacity, size_t *written)
{
	uint8_t bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN] = { 0 };
	size_t length;
	int ret;

	if (!record || !out || !written || !valid_edge(record))
		return -EINVAL;
	length = 112 + record->name_len + SHA256_DIGEST_LENGTH;
	if (capacity < length)
		return -ENOSPC;
	memcpy(bytes, edge_magic, sizeof(edge_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, record->phase);
	put_u32(bytes + 12, (uint32_t)length);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->sb_uuid, 16);
	memcpy(bytes + 48, record->parent_birth_id, 16);
	memcpy(bytes + 64, record->child_birth_id, 16);
	put_u64(bytes + 80, record->parent_inode_no);
	put_u64(bytes + 88, record->child_inode_no);
	put_u64(bytes + 96, record->cookie);
	put_u16(bytes + 104, record->name_len);
	memcpy(bytes + 112, record->name, record->name_len);
	ret = edge_digest(bytes, length - SHA256_DIGEST_LENGTH,
			  bytes + length - SHA256_DIGEST_LENGTH);
	if (ret)
		return ret;
	memcpy(out, bytes, length);
	*written = length;
	return 0;
}

int reffs_v4_rocksdb_edge_decode(const uint8_t *bytes, size_t length,
				 struct reffs_v4_rocksdb_edge *record)
{
	struct reffs_v4_rocksdb_edge staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length < REFFS_V4_ROCKSDB_EDGE_MIN_LEN ||
	    length > REFFS_V4_ROCKSDB_EDGE_MAX_LEN)
		return -EINVAL;
	if (memcmp(bytes, edge_magic, sizeof(edge_magic)) ||
	    get_u16(bytes + 8) != 4 || get_u32(bytes + 12) != length)
		return -EBADMSG;
	for (unsigned int i = 106; i < 112; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	staged.name_len = get_u16(bytes + 104);
	if (staged.name_len > REFFS_V4_ROCKSDB_EDGE_MAX_NAME ||
	    length != 112 + staged.name_len + SHA256_DIGEST_LENGTH)
		return -EBADMSG;
	ret = edge_digest(bytes, length - SHA256_DIGEST_LENGTH, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + length - SHA256_DIGEST_LENGTH,
			  sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	memcpy(staged.sb_uuid, bytes + 32, 16);
	memcpy(staged.parent_birth_id, bytes + 48, 16);
	memcpy(staged.child_birth_id, bytes + 64, 16);
	staged.parent_inode_no = get_u64(bytes + 80);
	staged.child_inode_no = get_u64(bytes + 88);
	staged.cookie = get_u64(bytes + 96);
	staged.phase = get_u16(bytes + 10);
	memcpy(staged.name, bytes + 112, staged.name_len);
	if (!valid_edge(&staged))
		return -EBADMSG;
	*record = staged;
	return 0;
}

int reffs_v4_rocksdb_edge_identity_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_parent_ino,
	const uint8_t expected_parent_birth_id[16],
	const struct reffs_v4_rocksdb_birth_index *child_index,
	const uint8_t *edge_key, size_t edge_key_length,
	const struct reffs_v4_rocksdb_edge *edge)
{
	uint8_t key_parent_birth[16];
	uint64_t key_cookie;
	int ret;

	if (!expected_parent_ino || !expected_parent_birth_id ||
	    !nonzero_id(expected_parent_birth_id) || !child_index ||
	    !edge_key || !edge)
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_join(
		namespace_record, sb_record, expected_sb_id, expected_sb_uuid);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_key_decode(edge_key, edge_key_length,
					       key_parent_birth, &key_cookie);
	if (ret)
		return -EBADMSG;
	if (!valid_edge(edge) ||
	    !((child_index->phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
	       (edge->phase == REFFS_V4_ROCKSDB_EDGE_PREPARING ||
		edge->phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)) ||
	      (child_index->phase == REFFS_V4_ROCKSDB_BIRTH_PUBLISHED &&
	       edge->phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)) ||
	    memcmp(edge->store_id, namespace_record->store_id, 16) ||
	    memcmp(edge->sb_uuid, expected_sb_uuid, 16) ||
	    memcmp(edge->parent_birth_id, expected_parent_birth_id, 16) ||
	    memcmp(edge->parent_birth_id, key_parent_birth, 16) ||
	    edge->parent_inode_no != expected_parent_ino ||
	    edge->cookie != key_cookie ||
	    memcmp(child_index->store_id, namespace_record->store_id, 16) ||
	    memcmp(child_index->sb_uuid, expected_sb_uuid, 16) ||
	    child_index->sb_id != expected_sb_id ||
	    memcmp(edge->child_birth_id, child_index->birth_id, 16) ||
	    edge->child_inode_no != child_index->inode_no)
		return -EBADMSG;
	return 0;
}

int reffs_v4_rocksdb_edge_set_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_edge_member *members, size_t count,
	size_t *validated_count)
{
	uint8_t encoded_index[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	int ret;

	if (!namespace_record || !sb_record || !parent || !members ||
	    !validated_count || !count || count > REFFS_V4_ROCKSDB_EDGE_SET_MAX)
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_join(namespace_record, sb_record,
					       parent->sb_id, parent->sb_uuid);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_encode(parent, encoded_index);
	if (ret)
		return ret;
	if (parent->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    memcmp(parent->store_id, namespace_record->store_id, 16) ||
	    memcmp(parent->birth_id, sb_record->selected_root_id, 16))
		return -EBADMSG;
	for (size_t i = 0; i < count; i++) {
		const struct reffs_v4_rocksdb_edge_member *member = &members[i];

		ret = reffs_v4_rocksdb_birth_index_encode(&member->child,
							  encoded_index);
		if (ret)
			return ret;
		ret = reffs_v4_rocksdb_edge_identity_join(
			namespace_record, sb_record, parent->sb_id,
			parent->sb_uuid, parent->inode_no, parent->birth_id,
			&member->child, member->key, sizeof(member->key),
			&member->edge);
		if (ret)
			return ret;
		if (member->child.inode_no == parent->inode_no ||
		    !memcmp(member->child.birth_id, parent->birth_id, 16) ||
		    member->child.allocation_serial ==
			    parent->allocation_serial)
			return -EBADMSG;
		for (size_t j = 0; j < i; j++) {
			const struct reffs_v4_rocksdb_edge_member *prior =
				&members[j];

			if (member->edge.cookie == prior->edge.cookie ||
			    (member->edge.name_len == prior->edge.name_len &&
			     !memcmp(member->edge.name, prior->edge.name,
				     member->edge.name_len)) ||
			    !memcmp(member->child.birth_id,
				    prior->child.birth_id, 16) ||
			    member->child.inode_no == prior->child.inode_no ||
			    member->child.allocation_serial ==
				    prior->child.allocation_serial)
				return -EBADMSG;
		}
	}
	*validated_count = count;
	return 0;
}
