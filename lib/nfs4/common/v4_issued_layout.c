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

#include "nfsv42_xdr.h"
#include "nfs4/v4_issued_layout.h"

static const uint8_t magic[8] = { 'R', 'F', 'G', 'R', 'N', 'T', '0', '4' };
static const uint8_t seal_domain[] = "REFFS-V4-ISSUED-LAYOUT";

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = (uint8_t)(value >> (24 - i * 8));
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = (value << 8) | p[i];
	return value;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = (value << 8) | p[i];
	return value;
}

static bool nonzero(const uint8_t *bytes, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= bytes[i];
	return any != 0;
}

static bool record_valid(const struct reffs_v4_issued_layout *record)
{
	return record && nonzero(record->store_id, 16) &&
	       nonzero(record->super_id, 16) && nonzero(record->file_id, 16) &&
	       nonzero(record->stateid, 16) && record->inode_no &&
	       record->grant_serial && record->clientid && record->encoding &&
	       (record->iomode == LAYOUTIOMODE4_READ ||
		record->iomode == LAYOUTIOMODE4_RW) &&
	       record->length &&
	       (record->length == UINT64_MAX ?
			record->offset == 0 :
			record->offset <= UINT64_MAX - record->length) &&
	       record->body && record->body_len &&
	       record->body_len <= REFFS_V4_ISSUED_LAYOUT_MAX_BODY;
}

/* Bind the entire fixed header and exact body, excluding the seal slot. */
static int seal(const uint8_t *bytes, size_t body_len, uint8_t digest[32])
{
	const size_t prefix = 144;
	const size_t input_len = sizeof(seal_domain) + prefix + body_len;
	uint8_t *input = malloc(input_len);

	if (!input)
		return -ENOMEM;
	memcpy(input, seal_domain, sizeof(seal_domain));
	memcpy(input + sizeof(seal_domain), bytes, prefix);
	memcpy(input + sizeof(seal_domain) + prefix,
	       bytes + REFFS_V4_ISSUED_LAYOUT_HEADER_LEN, body_len);
	if (!SHA256(input, input_len, digest)) {
		free(input);
		return -EIO;
	}
	free(input);
	return 0;
}

int reffs_v4_issued_layout_encode(const struct reffs_v4_issued_layout *record,
				  uint8_t *out, size_t capacity,
				  size_t *written)
{
	uint8_t *bytes;
	size_t length;
	int ret;

	if (!record_valid(record) || !out || !written)
		return -EINVAL;
	length = REFFS_V4_ISSUED_LAYOUT_HEADER_LEN + record->body_len;
	if (capacity < length)
		return -ENOSPC;
	bytes = calloc(1, length);
	if (!bytes)
		return -ENOMEM;
	memcpy(bytes, magic, sizeof(magic));
	put_u32(bytes + 8, 4);
	put_u32(bytes + 12, length);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->super_id, 16);
	memcpy(bytes + 48, record->file_id, 16);
	put_u64(bytes + 64, record->inode_no);
	put_u64(bytes + 72, record->grant_serial);
	put_u64(bytes + 80, record->clientid);
	memcpy(bytes + 88, record->client_verifier, 8);
	memcpy(bytes + 96, record->stateid, 16);
	put_u64(bytes + 112, record->offset);
	put_u64(bytes + 120, record->length);
	put_u32(bytes + 128, record->iomode);
	put_u32(bytes + 132, record->encoding);
	put_u32(bytes + 136, record->body_len);
	memcpy(bytes + REFFS_V4_ISSUED_LAYOUT_HEADER_LEN, record->body,
	       record->body_len);
	ret = seal(bytes, record->body_len, bytes + 144);
	if (!ret) {
		memcpy(out, bytes, length);
		*written = length;
	}
	free(bytes);
	return ret;
}

int reffs_v4_issued_layout_decode(const uint8_t *bytes, size_t length,
				  struct reffs_v4_issued_layout *record,
				  uint8_t *body_out, size_t body_capacity)
{
	struct reffs_v4_issued_layout next = { 0 };
	uint8_t expected[SHA256_DIGEST_LENGTH];
	uint32_t body_len;
	int ret;

	if (!bytes || !record || !body_out ||
	    length < REFFS_V4_ISSUED_LAYOUT_HEADER_LEN ||
	    length > REFFS_V4_ISSUED_LAYOUT_MAX_LEN ||
	    memcmp(bytes, magic, sizeof(magic)) || get_u32(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != length || get_u32(bytes + 140) != 0)
		return -EINVAL;
	body_len = get_u32(bytes + 136);
	if (!body_len || body_len > REFFS_V4_ISSUED_LAYOUT_MAX_BODY ||
	    length != REFFS_V4_ISSUED_LAYOUT_HEADER_LEN + body_len)
		return -EINVAL;
	if (body_capacity < body_len)
		return -ENOSPC;
	ret = seal(bytes, body_len, expected);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(bytes + 144, expected, sizeof(expected)))
		return -EBADMSG;
	memcpy(next.store_id, bytes + 16, 16);
	memcpy(next.super_id, bytes + 32, 16);
	memcpy(next.file_id, bytes + 48, 16);
	next.inode_no = get_u64(bytes + 64);
	next.grant_serial = get_u64(bytes + 72);
	next.clientid = get_u64(bytes + 80);
	memcpy(next.client_verifier, bytes + 88, 8);
	memcpy(next.stateid, bytes + 96, 16);
	next.offset = get_u64(bytes + 112);
	next.length = get_u64(bytes + 120);
	next.iomode = get_u32(bytes + 128);
	next.encoding = get_u32(bytes + 132);
	next.body_len = body_len;
	next.body = bytes + REFFS_V4_ISSUED_LAYOUT_HEADER_LEN;
	if (!record_valid(&next))
		return -EBADMSG;
	memmove(body_out, next.body, body_len);
	next.body = body_out;
	*record = next;
	return 0;
}
