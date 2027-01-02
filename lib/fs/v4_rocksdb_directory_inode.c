/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <sys/stat.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_rocksdb_root_inode_v2.h"

static const uint8_t dir_magic[8] = { 'R', '4', 'D', 'I', 'R', 'I', '1', 0 };
static const uint8_t dir_domain[] = "REFFS-V4-ROCKSDB-DIRECTORY-INODE";
static const uint8_t root_v2_magic[8] = {
	'R', '4', 'R', 'O', 'O', 'T', 'I', '2'
};
static const uint8_t root_v2_domain[] = "REFFS-V4-ROCKSDB-ROOT-INODE-V2";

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

static int64_t get_i64(const uint8_t *bytes)
{
	uint64_t value = get_u64(bytes);

	return value <= INT64_MAX ? (int64_t)value : -1 - (int64_t)~value;
}

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool
valid_directory_kind(const struct reffs_v4_rocksdb_directory_inode *record,
		     bool root)
{
	const struct reffs_v4_inode_metadata *m;

	if (!record || !nonzero_id(record->store_id) ||
	    !nonzero_id(record->sb_uuid) || !nonzero_id(record->birth_id) ||
	    !nonzero_id(record->parent_birth_id) ||
	    (root ? memcmp(record->birth_id, record->parent_birth_id, 16) :
		    !memcmp(record->birth_id, record->parent_birth_id, 16)) ||
	    !record->inode_no || !record->revision ||
	    (record->phase != REFFS_V4_ROCKSDB_DIR_PREPARING &&
	     record->phase != REFFS_V4_ROCKSDB_DIR_ENABLED))
		return false;
	m = &record->metadata;
	if (m->mode > UINT16_MAX || (m->mode & S_IFMT) != S_IFDIR ||
	    m->nlink < 2 || m->size < 0 || !m->parent_ino ||
	    (root ? m->parent_ino != record->inode_no :
		    m->parent_ino == record->inode_no) ||
	    m->sec_label_len > REFFS_V4_INODE_MAX_LABEL || m->dev_major ||
	    m->dev_minor)
		return false;
	for (unsigned int i = 0; i < 4; i++)
		if (m->times[i].nanoseconds >= 1000000000U)
			return false;
	return true;
}

static int dir_digest(const uint8_t *domain, size_t domain_len,
		      const uint8_t *bytes, size_t prefix_len,
		      uint8_t digest[SHA256_DIGEST_LENGTH])
{
	uint8_t input[sizeof(dir_domain) + REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN -
		      SHA256_DIGEST_LENGTH];

	if (domain_len > sizeof(dir_domain))
		return -EINVAL;
	memcpy(input, domain, domain_len);
	memcpy(input + domain_len, bytes, prefix_len);
	return SHA256(input, domain_len + prefix_len, digest) ? 0 : -EIO;
}

static int directory_inode_encode_kind(
	const struct reffs_v4_rocksdb_directory_inode *record, bool root,
	uint8_t *out, size_t capacity, size_t *written)
{
	uint8_t bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN] = { 0 };
	const struct reffs_v4_inode_metadata *m;
	size_t total;
	int ret;

	if (!out || !written || !valid_directory_kind(record, root))
		return -EINVAL;
	m = &record->metadata;
	total = REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN + m->sec_label_len;
	if (capacity < total)
		return -ENOSPC;
	memcpy(bytes, root ? root_v2_magic : dir_magic, sizeof(dir_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, record->phase);
	put_u32(bytes + 12, (uint32_t)total);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->sb_uuid, 16);
	memcpy(bytes + 48, record->birth_id, 16);
	memcpy(bytes + 64, record->parent_birth_id, 16);
	put_u64(bytes + 80, record->inode_no);
	put_u64(bytes + 88, record->revision);
	put_u64(bytes + 96, m->uid);
	put_u64(bytes + 104, m->gid);
	put_u32(bytes + 112, m->nlink);
	put_u32(bytes + 116, m->mode);
	put_u64(bytes + 120, (uint64_t)m->size);
	for (unsigned int i = 0; i < 4; i++) {
		put_u64(bytes + 128 + i * 12, (uint64_t)m->times[i].seconds);
		put_u32(bytes + 136 + i * 12, m->times[i].nanoseconds);
	}
	put_u64(bytes + 176, m->changeid);
	put_u64(bytes + 184, m->attr_flags);
	put_u64(bytes + 192, m->parent_ino);
	put_u32(bytes + 200, m->dev_major);
	put_u32(bytes + 204, m->dev_minor);
	put_u32(bytes + 208, m->sec_label_lfs);
	put_u32(bytes + 212, m->sec_label_pi);
	put_u16(bytes + 216, m->sec_label_len);
	memcpy(bytes + 224, m->sec_label, m->sec_label_len);
	ret = dir_digest(root ? root_v2_domain : dir_domain,
			 root ? sizeof(root_v2_domain) : sizeof(dir_domain),
			 bytes, total - SHA256_DIGEST_LENGTH,
			 bytes + total - SHA256_DIGEST_LENGTH);
	if (ret)
		return ret;
	memcpy(out, bytes, total);
	*written = total;
	return 0;
}

static int
directory_inode_decode_kind(const uint8_t *bytes, size_t length, bool root,
			    struct reffs_v4_rocksdb_directory_inode *record)
{
	struct reffs_v4_rocksdb_directory_inode staged = { 0 };
	struct reffs_v4_inode_metadata *m = &staged.metadata;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint16_t label_len;
	uint8_t reserved = 0;
	int ret;

	if (!bytes || !record || length < REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN ||
	    length > REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN)
		return -EINVAL;
	if (memcmp(bytes, root ? root_v2_magic : dir_magic,
		   sizeof(dir_magic)) ||
	    get_u16(bytes + 8) != 4 || get_u32(bytes + 12) != length)
		return -EBADMSG;
	label_len = get_u16(bytes + 216);
	if (label_len > REFFS_V4_INODE_MAX_LABEL ||
	    length != REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN + label_len)
		return -EBADMSG;
	for (unsigned int i = 218; i < 224; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	ret = dir_digest(root ? root_v2_domain : dir_domain,
			 root ? sizeof(root_v2_domain) : sizeof(dir_domain),
			 bytes, length - SHA256_DIGEST_LENGTH, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + length - SHA256_DIGEST_LENGTH,
			  sizeof(digest)))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	memcpy(staged.sb_uuid, bytes + 32, 16);
	memcpy(staged.birth_id, bytes + 48, 16);
	memcpy(staged.parent_birth_id, bytes + 64, 16);
	staged.inode_no = get_u64(bytes + 80);
	staged.revision = get_u64(bytes + 88);
	staged.phase = get_u16(bytes + 10);
	m->uid = get_u64(bytes + 96);
	m->gid = get_u64(bytes + 104);
	m->nlink = get_u32(bytes + 112);
	m->mode = get_u32(bytes + 116);
	m->size = get_i64(bytes + 120);
	for (unsigned int i = 0; i < 4; i++) {
		m->times[i].seconds = get_i64(bytes + 128 + i * 12);
		m->times[i].nanoseconds = get_u32(bytes + 136 + i * 12);
	}
	m->changeid = get_u64(bytes + 176);
	m->attr_flags = get_u64(bytes + 184);
	m->parent_ino = get_u64(bytes + 192);
	m->dev_major = get_u32(bytes + 200);
	m->dev_minor = get_u32(bytes + 204);
	m->sec_label_lfs = get_u32(bytes + 208);
	m->sec_label_pi = get_u32(bytes + 212);
	m->sec_label_len = label_len;
	memcpy(m->sec_label, bytes + 224, label_len);
	if (!valid_directory_kind(&staged, root))
		return -EBADMSG;
	*record = staged;
	return 0;
}

int reffs_v4_rocksdb_directory_inode_encode(
	const struct reffs_v4_rocksdb_directory_inode *record, uint8_t *out,
	size_t capacity, size_t *written)
{
	return directory_inode_encode_kind(record, false, out, capacity,
					   written);
}

int reffs_v4_rocksdb_directory_inode_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_directory_inode *record)
{
	return directory_inode_decode_kind(bytes, length, false, record);
}

int reffs_v4_rocksdb_root_inode_v2_encode(
	const struct reffs_v4_rocksdb_root_inode_v2 *root, uint8_t *out,
	size_t capacity, size_t *written)
{
	return directory_inode_encode_kind(root ? &root->inode : NULL, true,
					   out, capacity, written);
}

int reffs_v4_rocksdb_root_inode_v2_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_root_inode_v2 *root)
{
	if (!root)
		return -EINVAL;
	return directory_inode_decode_kind(bytes, length, true, &root->inode);
}

static bool root_time_before(const struct reffs_v4_inode_time *a,
			     const struct reffs_v4_inode_time *b)
{
	return a->seconds < b->seconds ||
	       (a->seconds == b->seconds && a->nanoseconds < b->nanoseconds);
}

int reffs_v4_rocksdb_root_inode_v2_directory_transition(
	const struct reffs_v4_rocksdb_root_inode_v2 *before,
	const struct reffs_v4_rocksdb_root_inode_v2 *after)
{
	struct reffs_v4_rocksdb_root_inode_v2 expected;
	uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t after_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t expected_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	size_t before_len, after_len, expected_len;
	int ret;

	if (!before || !after)
		return -EINVAL;
	ret = reffs_v4_rocksdb_root_inode_v2_encode(
		before, before_bytes, sizeof(before_bytes), &before_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_root_inode_v2_encode(
		after, after_bytes, sizeof(after_bytes), &after_len);
	if (ret)
		return ret;
	if (before->inode.phase != REFFS_V4_ROCKSDB_DIR_ENABLED ||
	    after->inode.phase != REFFS_V4_ROCKSDB_DIR_ENABLED ||
	    before->inode.revision == UINT64_MAX ||
	    before->inode.metadata.changeid == UINT64_MAX ||
	    before->inode.metadata.nlink == UINT32_MAX ||
	    root_time_before(&after->inode.metadata.times[2],
			     &before->inode.metadata.times[2]) ||
	    root_time_before(&after->inode.metadata.times[3],
			     &before->inode.metadata.times[3]))
		return -EBADMSG;
	expected = *before;
	expected.inode.revision++;
	expected.inode.metadata.nlink++;
	expected.inode.metadata.changeid++;
	expected.inode.metadata.times[2] = after->inode.metadata.times[2];
	expected.inode.metadata.times[3] = after->inode.metadata.times[3];
	ret = reffs_v4_rocksdb_root_inode_v2_encode(&expected, expected_bytes,
						    sizeof(expected_bytes),
						    &expected_len);
	if (ret)
		return ret;
	return expected_len == after_len &&
			       !memcmp(expected_bytes, after_bytes, after_len) ?
		       0 :
		       -EBADMSG;
}

int reffs_v4_rocksdb_root_inode_v2_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *root_index,
	const struct reffs_v4_rocksdb_root_inode_v2 *root)
{
	uint8_t encoded_index[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	const struct reffs_v4_rocksdb_directory_inode *inode;
	int ret;

	if (!namespace_record || !sb_record || !root_index || !root)
		return -EINVAL;
	ret = reffs_v4_rocksdb_birth_index_encode(root_index, encoded_index);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_sb_binding_join(namespace_record, sb_record,
					       root_index->sb_id,
					       root_index->sb_uuid);
	if (ret)
		return ret;
	inode = &root->inode;
	if (!valid_directory_kind(inode, true) ||
	    root_index->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    inode->phase != REFFS_V4_ROCKSDB_DIR_ENABLED ||
	    memcmp(root_index->birth_id, sb_record->selected_root_id, 16) ||
	    memcmp(root_index->store_id, namespace_record->store_id, 16) ||
	    memcmp(inode->store_id, namespace_record->store_id, 16) ||
	    memcmp(inode->sb_uuid, sb_record->sb_uuid, 16) ||
	    memcmp(inode->birth_id, root_index->birth_id, 16) ||
	    inode->inode_no != root_index->inode_no)
		return -EBADMSG;
	return 0;
}

int reffs_v4_rocksdb_directory_inode_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_birth_index *child,
	const uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN],
	const struct reffs_v4_rocksdb_edge *edge,
	const struct reffs_v4_rocksdb_directory_inode *directory)
{
	uint8_t encoded[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	int ret;

	if (!namespace_record || !sb_record || !parent || !child || !edge_key ||
	    !edge || !directory)
		return -EINVAL;
	ret = reffs_v4_rocksdb_birth_index_encode(parent, encoded);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_encode(child, encoded);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_identity_join(
		namespace_record, sb_record, parent->sb_id, parent->sb_uuid,
		parent->inode_no, parent->birth_id, child, edge_key,
		REFFS_V4_ROCKSDB_EDGE_KEY_LEN, edge);
	if (ret)
		return ret;
	if (!valid_directory_kind(directory, false) ||
	    parent->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    !parent->allocation_serial || !child->allocation_serial ||
	    parent->allocation_serial == child->allocation_serial ||
	    !memcmp(parent->birth_id, child->birth_id, 16) ||
	    parent->inode_no == child->inode_no ||
	    memcmp(parent->store_id, namespace_record->store_id, 16) ||
	    memcmp(parent->sb_uuid, sb_record->sb_uuid, 16) ||
	    memcmp(directory->store_id, namespace_record->store_id, 16) ||
	    memcmp(directory->sb_uuid, sb_record->sb_uuid, 16) ||
	    memcmp(directory->birth_id, child->birth_id, 16) ||
	    memcmp(directory->parent_birth_id, parent->birth_id, 16) ||
	    directory->inode_no != child->inode_no ||
	    directory->metadata.parent_ino != parent->inode_no ||
	    directory->phase !=
		    (edge->phase == REFFS_V4_ROCKSDB_EDGE_PREPARING ?
			     REFFS_V4_ROCKSDB_DIR_PREPARING :
			     REFFS_V4_ROCKSDB_DIR_ENABLED))
		return -EBADMSG;
	return 0;
}
