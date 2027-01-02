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
#include <openssl/evp.h>

#include "nfsv42_xdr.h"
#include "nfs4/v4_ioerr_batch.h"

static const uint8_t magic[8] = { 'R', 'F', 'I', 'O', 'B', 'M', '0', '4' };
static const uint8_t seal_domain[] = "REFFS-V4-IOERR-BATCH";
static const uint8_t key_domain[] = "REFFS-V4-IOERR-BATCH-KEY";
static const char hex[] = "0123456789abcdef";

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

static bool identity_valid(const struct reffs_v4_ioerr_batch *batch)
{
	return batch && nonzero(batch->store_id, 16) &&
	       nonzero(batch->super_id, 16) && nonzero(batch->file_id, 16) &&
	       nonzero(batch->stateid, 16) && batch->inode_no &&
	       batch->grant_serial && batch->clientid && batch->reclaim <= 1 &&
	       batch->layout_type == LAYOUT4_FLEX_FILES_V2 &&
	       (batch->iomode == LAYOUTIOMODE4_READ ||
		batch->iomode == LAYOUTIOMODE4_RW ||
		batch->iomode == LAYOUTIOMODE4_ANY) &&
	       batch->length &&
	       (batch->length == UINT64_MAX ?
			batch->offset == 0 :
			batch->offset <= UINT64_MAX - batch->length);
}

static void put_identity(uint8_t *bytes,
			 const struct reffs_v4_ioerr_batch *batch)
{
	memcpy(bytes + 16, batch->store_id, 16);
	memcpy(bytes + 32, batch->super_id, 16);
	memcpy(bytes + 48, batch->file_id, 16);
	put_u64(bytes + 64, batch->inode_no);
	put_u64(bytes + 72, batch->grant_serial);
	put_u64(bytes + 80, batch->clientid);
	memcpy(bytes + 88, batch->client_verifier, 8);
	memcpy(bytes + 96, batch->stateid, 16);
	put_u32(bytes + 112, batch->reclaim);
	put_u32(bytes + 116, batch->layout_type);
	put_u32(bytes + 120, batch->iomode);
	put_u64(bytes + 128, batch->offset);
	put_u64(bytes + 136, batch->length);
}

static int domain_hash(const uint8_t *domain, size_t domain_len,
		       const uint8_t *bytes, size_t length, uint8_t digest[32])
{
	EVP_MD_CTX *context = EVP_MD_CTX_new();
	unsigned int written = 0;
	int ret = -EIO;

	if (!context)
		return -ENOMEM;
	if (EVP_DigestInit_ex(context, EVP_sha256(), NULL) == 1 &&
	    EVP_DigestUpdate(context, domain, domain_len) == 1 &&
	    EVP_DigestUpdate(context, bytes, length) == 1 &&
	    EVP_DigestFinal_ex(context, digest, &written) == 1 && written == 32)
		ret = 0;
	EVP_MD_CTX_free(context);
	return ret;
}

int reffs_v4_ioerr_batch_name(const struct reffs_v4_ioerr_batch *batch,
			      char *name, size_t capacity)
{
	uint8_t identity[144] = { 0 }, digest[32];
	char computed[REFFS_V4_IOERR_BATCH_NAME_LEN];
	int ret;

	if (!identity_valid(batch) || !name)
		return -EINVAL;
	if (capacity < sizeof(computed))
		return -ENOSPC;
	put_identity(identity, batch);
	ret = domain_hash(key_domain, sizeof(key_domain), identity + 16, 128,
			  digest);
	if (ret)
		return ret;
	memcpy(computed, "batch-", 6);
	for (unsigned int i = 0; i < 32; i++) {
		computed[6 + i * 2] = hex[digest[i] >> 4];
		computed[7 + i * 2] = hex[digest[i] & 15];
	}
	memcpy(computed + 70, ".rec", 4);
	computed[74] = '\0';
	memcpy(name, computed, sizeof(computed));
	return 0;
}

int reffs_v4_ioerr_batch_encode(const struct reffs_v4_ioerr_batch *batch,
				uint8_t *out, size_t capacity, size_t *written)
{
	uint8_t *bytes;
	size_t length;
	int ret;

	if (!identity_valid(batch) || !out || !written ||
	    !batch->receipt_count || !batch->receipt_seals ||
	    batch->receipt_count >
		    (UINT32_MAX - REFFS_V4_IOERR_BATCH_FIXED_LEN) / 32)
		return -EINVAL;
	length = REFFS_V4_IOERR_BATCH_FIXED_LEN +
		 (size_t)batch->receipt_count * 32;
	if (capacity < length)
		return -ENOSPC;
	bytes = calloc(1, length);
	if (!bytes)
		return -ENOMEM;
	memcpy(bytes, magic, sizeof(magic));
	put_u32(bytes + 8, 4);
	put_u32(bytes + 12, length);
	put_identity(bytes, batch);
	memcpy(bytes + 144, batch->raw_body_digest, 32);
	put_u32(bytes + 176, batch->receipt_count);
	memcpy(bytes + 184, batch->receipt_seals,
	       (size_t)batch->receipt_count * 32);
	ret = domain_hash(seal_domain, sizeof(seal_domain), bytes, length - 32,
			  bytes + length - 32);
	if (!ret) {
		memcpy(out, bytes, length);
		*written = length;
	}
	free(bytes);
	return ret;
}

int reffs_v4_ioerr_batch_decode(const uint8_t *bytes, size_t length,
				struct reffs_v4_ioerr_batch *batch,
				uint8_t *receipt_seals_out,
				size_t receipt_capacity)
{
	struct reffs_v4_ioerr_batch staged = { 0 };
	uint8_t expected[32];
	uint32_t count;
	int ret;

	if (!bytes || !batch || length < REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 ||
	    length > UINT32_MAX || memcmp(bytes, magic, sizeof(magic)) ||
	    get_u32(bytes + 8) != 4 || get_u32(bytes + 12) != length ||
	    get_u32(bytes + 124) || get_u32(bytes + 180))
		return -EINVAL;
	count = get_u32(bytes + 176);
	if (!count ||
	    count > (UINT32_MAX - REFFS_V4_IOERR_BATCH_FIXED_LEN) / 32 ||
	    length != REFFS_V4_IOERR_BATCH_FIXED_LEN + (size_t)count * 32)
		return -EINVAL;
	if (receipt_capacity < count)
		return -ENOSPC;
	if (!receipt_seals_out)
		return -EINVAL;
	ret = domain_hash(seal_domain, sizeof(seal_domain), bytes, length - 32,
			  expected);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(bytes + length - 32, expected, 32))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 16, 16);
	memcpy(staged.super_id, bytes + 32, 16);
	memcpy(staged.file_id, bytes + 48, 16);
	staged.inode_no = get_u64(bytes + 64);
	staged.grant_serial = get_u64(bytes + 72);
	staged.clientid = get_u64(bytes + 80);
	memcpy(staged.client_verifier, bytes + 88, 8);
	memcpy(staged.stateid, bytes + 96, 16);
	staged.reclaim = get_u32(bytes + 112);
	staged.layout_type = get_u32(bytes + 116);
	staged.iomode = get_u32(bytes + 120);
	staged.offset = get_u64(bytes + 128);
	staged.length = get_u64(bytes + 136);
	memcpy(staged.raw_body_digest, bytes + 144, 32);
	staged.receipt_count = count;
	if (!identity_valid(&staged))
		return -EBADMSG;
	memmove(receipt_seals_out, bytes + 184, (size_t)count * 32);
	staged.receipt_seals = receipt_seals_out;
	*batch = staged;
	return 0;
}
