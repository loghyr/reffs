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

#include "reffs/v4_inode_codec.h"

static const uint8_t inode_magic[8] = { 'R', 'F', 'I', 'N', 'O', 'D', 'E', '4' };
static const uint8_t inode_domain[] = "REFFS-V4-INODE"; /* includes NUL */

static void put_u16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void put_u32(uint8_t *p, uint32_t v)
{
	for (unsigned i = 0; i < 4; i++)
		p[i] = (uint8_t)(v >> (24 - 8 * i));
}

static void put_u64(uint8_t *p, uint64_t v)
{
	for (unsigned i = 0; i < 8; i++)
		p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static uint16_t get_u16(const uint8_t *p)
{
	return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t v = 0;
	for (unsigned i = 0; i < 4; i++)
		v = (v << 8) | p[i];
	return v;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t v = 0;
	for (unsigned i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static int64_t get_i64(const uint8_t *p)
{
	uint64_t u = get_u64(p);
	return u <= INT64_MAX ? (int64_t)u : -1 - (int64_t)~u;
}

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;
	for (unsigned i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool record_valid(const struct reffs_v4_inode_record *r)
{
	if (!nonzero_id(r->store_id) || !nonzero_id(r->super_id) ||
	    !nonzero_id(r->file_id) || !r->inode_no || !r->revision ||
	    (r->phase != REFFS_V4_INODE_PREPARING &&
	     r->phase != REFFS_V4_INODE_ENABLED))
		return false;
	const struct reffs_v4_inode_metadata *m = &r->metadata;
	if (!m->nlink || m->mode > UINT16_MAX ||
	    (m->mode & S_IFMT) != S_IFREG || m->size < 0 ||
	    m->sec_label_len > REFFS_V4_INODE_MAX_LABEL)
		return false;
	for (unsigned i = 0; i < 4; i++) {
		if (m->times[i].nanoseconds >= 1000000000U)
			return false;
	}
	return true;
}

static int seal(uint8_t *out, size_t prefix_len)
{
	uint8_t input[sizeof(inode_domain) + REFFS_V4_INODE_MAX_LEN -
		      SHA256_DIGEST_LENGTH];
	memcpy(input, inode_domain, sizeof(inode_domain));
	memcpy(input + sizeof(inode_domain), out, prefix_len);
	return SHA256(input, sizeof(inode_domain) + prefix_len,
		      out + prefix_len) ?
		       0 :
		       -EIO;
}

int reffs_v4_inode_encode(const struct reffs_v4_inode_record *r, uint8_t *out,
			  size_t capacity, size_t *written)
{
	if (!r || !out || !written || !record_valid(r))
		return -EINVAL;
	size_t total = REFFS_V4_INODE_MIN_LEN + r->metadata.sec_label_len;
	if (capacity < total)
		return -ENOSPC;
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN] = { 0 };
	memcpy(bytes, inode_magic, sizeof(inode_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, r->phase);
	put_u32(bytes + 12, (uint32_t)total);
	memcpy(bytes + 16, r->store_id, 16);
	memcpy(bytes + 32, r->super_id, 16);
	memcpy(bytes + 48, r->file_id, 16);
	put_u64(bytes + 64, r->inode_no);
	put_u64(bytes + 72, r->revision);
	const struct reffs_v4_inode_metadata *m = &r->metadata;
	put_u64(bytes + 80, m->uid);
	put_u64(bytes + 88, m->gid);
	put_u32(bytes + 96, m->nlink);
	put_u32(bytes + 100, m->mode);
	put_u64(bytes + 104, (uint64_t)m->size);
	for (unsigned i = 0; i < 4; i++) {
		put_u64(bytes + 112 + i * 12, (uint64_t)m->times[i].seconds);
		put_u32(bytes + 120 + i * 12, m->times[i].nanoseconds);
	}
	put_u64(bytes + 160, m->changeid);
	put_u64(bytes + 168, m->attr_flags);
	put_u64(bytes + 176, m->parent_ino);
	put_u32(bytes + 184, m->dev_major);
	put_u32(bytes + 188, m->dev_minor);
	put_u32(bytes + 192, m->sec_label_lfs);
	put_u32(bytes + 196, m->sec_label_pi);
	put_u16(bytes + 200, m->sec_label_len);
	memcpy(bytes + 208, m->sec_label, m->sec_label_len);
	int ret = seal(bytes, total - SHA256_DIGEST_LENGTH);
	if (ret)
		return ret;
	memcpy(out, bytes, total);
	*written = total;
	return 0;
}

int reffs_v4_inode_decode(const uint8_t *bytes, size_t length,
			  struct reffs_v4_inode_record *r)
{
	if (!bytes || !r || length < REFFS_V4_INODE_MIN_LEN ||
	    length > REFFS_V4_INODE_MAX_LEN)
		return -EINVAL;
	if (memcmp(bytes, inode_magic, sizeof(inode_magic)) ||
	    get_u16(bytes + 8) != 4 || get_u32(bytes + 12) != length)
		return -EBADMSG;
	uint16_t label_len = get_u16(bytes + 200);
	if (label_len > REFFS_V4_INODE_MAX_LABEL ||
	    length != REFFS_V4_INODE_MIN_LEN + label_len ||
	    get_u16(bytes + 202) || get_u16(bytes + 204) ||
	    get_u16(bytes + 206))
		return -EBADMSG;
	uint8_t seal_input[sizeof(inode_domain) + REFFS_V4_INODE_MAX_LEN -
			   SHA256_DIGEST_LENGTH];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	memcpy(seal_input, inode_domain, sizeof(inode_domain));
	memcpy(seal_input + sizeof(inode_domain), bytes,
	       length - SHA256_DIGEST_LENGTH);
	if (!SHA256(seal_input,
		    sizeof(inode_domain) + length - SHA256_DIGEST_LENGTH,
		    digest) ||
	    CRYPTO_memcmp(digest, bytes + length - SHA256_DIGEST_LENGTH,
			  SHA256_DIGEST_LENGTH))
		return -EBADMSG;
	struct reffs_v4_inode_record tmp = { 0 };
	memcpy(tmp.store_id, bytes + 16, 16);
	memcpy(tmp.super_id, bytes + 32, 16);
	memcpy(tmp.file_id, bytes + 48, 16);
	tmp.inode_no = get_u64(bytes + 64);
	tmp.revision = get_u64(bytes + 72);
	tmp.phase = get_u16(bytes + 10);
	struct reffs_v4_inode_metadata *m = &tmp.metadata;
	m->uid = get_u64(bytes + 80);
	m->gid = get_u64(bytes + 88);
	m->nlink = get_u32(bytes + 96);
	m->mode = get_u32(bytes + 100);
	m->size = get_i64(bytes + 104);
	for (unsigned i = 0; i < 4; i++) {
		m->times[i].seconds = get_i64(bytes + 112 + i * 12);
		m->times[i].nanoseconds = get_u32(bytes + 120 + i * 12);
	}
	m->changeid = get_u64(bytes + 160);
	m->attr_flags = get_u64(bytes + 168);
	m->parent_ino = get_u64(bytes + 176);
	m->dev_major = get_u32(bytes + 184);
	m->dev_minor = get_u32(bytes + 188);
	m->sec_label_lfs = get_u32(bytes + 192);
	m->sec_label_pi = get_u32(bytes + 196);
	m->sec_label_len = label_len;
	memcpy(m->sec_label, bytes + 208, label_len);
	if (!record_valid(&tmp))
		return -EBADMSG;
	*r = tmp;
	return 0;
}
