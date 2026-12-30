/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "nfs4/v4_ioerr_receipt.h"

static const uint8_t magic[8] = { 'R', 'F', 'I', 'O', 'R', 'C', '0', '4' };
static const uint8_t seal_domain[] = "REFFS-V4-IOERR-RECEIPT";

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

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool receipt_valid(const struct reffs_v4_ioerr_receipt *r)
{
	return nonzero_id(r->store_id) && nonzero_id(r->super_id) &&
	       nonzero_id(r->file_id) && r->inode_no && r->length &&
	       r->offset <= UINT64_MAX - r->length && r->status && r->opnum;
}

static int receipt_seal(const uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN],
			uint8_t digest[SHA256_DIGEST_LENGTH])
{
	uint8_t input[sizeof(seal_domain) + REFFS_V4_IOERR_RECEIPT_LEN -
		      SHA256_DIGEST_LENGTH];

	memcpy(input, seal_domain, sizeof(seal_domain));
	memcpy(input + sizeof(seal_domain), bytes,
	       REFFS_V4_IOERR_RECEIPT_LEN - SHA256_DIGEST_LENGTH);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_ioerr_receipt_encode(const struct reffs_v4_ioerr_receipt *r,
				  uint8_t *out, size_t capacity)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN] = { 0 };
	int ret;

	if (!r || !out || !receipt_valid(r))
		return -EINVAL;
	if (capacity < sizeof(bytes))
		return -ENOSPC;
	memcpy(bytes, magic, sizeof(magic));
	put_u32(bytes + 8, 4);
	put_u32(bytes + 12, sizeof(bytes));
	memcpy(bytes + 16, r->store_id, 16);
	memcpy(bytes + 32, r->super_id, 16);
	memcpy(bytes + 48, r->file_id, 16);
	put_u64(bytes + 64, r->inode_no);
	memcpy(bytes + 72, r->stateid, 16);
	memcpy(bytes + 88, r->deviceid, 16);
	put_u64(bytes + 104, r->offset);
	put_u64(bytes + 112, r->length);
	put_u32(bytes + 120, r->status);
	put_u32(bytes + 124, r->opnum);
	ret = receipt_seal(bytes, bytes + 128);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_ioerr_receipt_decode(const uint8_t *bytes, size_t length,
				  struct reffs_v4_ioerr_receipt *r)
{
	uint8_t expected[SHA256_DIGEST_LENGTH];
	struct reffs_v4_ioerr_receipt decoded = { 0 };
	int ret;

	if (!bytes || !r)
		return -EINVAL;
	if (length != REFFS_V4_IOERR_RECEIPT_LEN ||
	    memcmp(bytes, magic, sizeof(magic)) || get_u32(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != REFFS_V4_IOERR_RECEIPT_LEN)
		return -EBADMSG;
	ret = receipt_seal(bytes, expected);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(expected, bytes + 128, sizeof(expected)))
		return -EBADMSG;
	memcpy(decoded.store_id, bytes + 16, 16);
	memcpy(decoded.super_id, bytes + 32, 16);
	memcpy(decoded.file_id, bytes + 48, 16);
	decoded.inode_no = get_u64(bytes + 64);
	memcpy(decoded.stateid, bytes + 72, 16);
	memcpy(decoded.deviceid, bytes + 88, 16);
	decoded.offset = get_u64(bytes + 104);
	decoded.length = get_u64(bytes + 112);
	decoded.status = get_u32(bytes + 120);
	decoded.opnum = get_u32(bytes + 124);
	if (!receipt_valid(&decoded))
		return -EBADMSG;
	*r = decoded;
	return 0;
}
