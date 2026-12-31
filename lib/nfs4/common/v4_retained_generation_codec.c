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
#include <openssl/evp.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_retained_generation_codec.h"

static const uint8_t generation_magic[8] = { 'R', 'F', 'V', '4',
					     'G', 'E', 'N', 'R' };
static const uint8_t generation_domain[] = "REFFS-V4-RETAINED-GENERATION";

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = value << 8 | p[i];
	return value;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | p[i];
	return value;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = value >> (24 - 8 * i);
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = value >> (56 - 8 * i);
}

static bool nonzero(const uint8_t *p, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= p[i];
	return any != 0;
}

static int seal(const uint8_t *bytes, size_t length, uint8_t digest[32])
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int written = 0;
	int ok;

	if (!ctx)
		return -ENOMEM;
	ok = EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) &&
	     EVP_DigestUpdate(ctx, generation_domain,
			      sizeof(generation_domain) - 1) &&
	     EVP_DigestUpdate(ctx, bytes, length) &&
	     EVP_DigestFinal_ex(ctx, digest, &written);
	EVP_MD_CTX_free(ctx);
	return ok && written == 32 ? 0 : -EIO;
}

static int
generation_checksum(const struct reffs_v4_retained_generation *record)
{
	uint8_t computed[64] = { 0 };
	uint32_t computed_len = 0;
	chunk_guard4 guard = { .cg_gen_id = record->guard_gen,
			       .cg_client_id = record->guard_client };
	chunk_owner4 owner = { .co_cohort_id = record->owner_cohort,
			       .co_client_id = record->owner_client,
			       .co_id = record->owner_id };
	int expected_len, ret;

	expected_len = chunk_checksum_expected_len(record->algorithm);
	if (expected_len < 0 ||
	    record->checksum_len != (uint32_t)expected_len ||
	    nonzero(record->checksum + record->checksum_len,
		    sizeof(record->checksum) - record->checksum_len))
		return -EINVAL;
	ret = chunk_checksum_generation_digest(
		record->algorithm, &guard, &owner, record->payload_id,
		record->payload, record->payload_len, computed, &computed_len);
	if (ret)
		return ret;
	if (computed_len != record->checksum_len ||
	    (computed_len &&
	     CRYPTO_memcmp(computed, record->checksum, computed_len)))
		return -EBADMSG;
	return 0;
}

static bool
generation_identity_valid(const struct reffs_v4_retained_generation *record)
{
	return nonzero(record->store_id, 16) && nonzero(record->super_id, 16) &&
	       nonzero(record->file_id, 16) &&
	       nonzero(record->generation_id, 16) &&
	       memcmp(record->generation_id, record->predecessor_id, 16) &&
	       record->inode_no && record->payload && record->payload_len &&
	       record->payload_len <= REFFS_V4_RETAINED_GENERATION_MAX_PAYLOAD;
}

int reffs_v4_retained_generation_encode(
	const struct reffs_v4_retained_generation *record, uint8_t *bytes,
	size_t capacity, size_t *length)
{
	uint8_t *staged;
	size_t size;
	int ret;

	if (!record || !bytes || !length || !generation_identity_valid(record))
		return -EINVAL;
	ret = generation_checksum(record);
	if (ret)
		return ret;
	size = REFFS_V4_RETAINED_GENERATION_HEADER_LEN + record->checksum_len +
	       record->payload_len + REFFS_V4_RETAINED_GENERATION_SEAL_LEN;
	if (capacity < size)
		return -ENOSPC;
	staged = malloc(size);
	if (!staged)
		return -ENOMEM;
	memcpy(staged, generation_magic, sizeof(generation_magic));
	put_u32(staged + 8, 1);
	put_u32(staged + 12, REFFS_V4_RETAINED_GENERATION_HEADER_LEN);
	memcpy(staged + 16, record->store_id, 16);
	memcpy(staged + 32, record->super_id, 16);
	memcpy(staged + 48, record->file_id, 16);
	memcpy(staged + 64, record->generation_id, 16);
	memcpy(staged + 80, record->predecessor_id, 16);
	put_u64(staged + 96, record->inode_no);
	put_u64(staged + 104, record->index);
	put_u32(staged + 112, record->guard_gen);
	put_u32(staged + 116, record->guard_client);
	put_u64(staged + 120, record->owner_cohort);
	put_u32(staged + 128, record->owner_client);
	put_u32(staged + 132, record->owner_id);
	put_u32(staged + 136, record->payload_id);
	put_u32(staged + 140, record->algorithm);
	put_u32(staged + 144, record->checksum_len);
	put_u32(staged + 148, record->payload_len);
	memcpy(staged + REFFS_V4_RETAINED_GENERATION_HEADER_LEN,
	       record->checksum, record->checksum_len);
	memcpy(staged + REFFS_V4_RETAINED_GENERATION_HEADER_LEN +
		       record->checksum_len,
	       record->payload, record->payload_len);
	ret = seal(staged, size - REFFS_V4_RETAINED_GENERATION_SEAL_LEN,
		   staged + size - REFFS_V4_RETAINED_GENERATION_SEAL_LEN);
	if (!ret) {
		memcpy(bytes, staged, size);
		*length = size;
	}
	free(staged);
	return ret;
}

int reffs_v4_retained_generation_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_retained_generation *result)
{
	struct reffs_v4_retained_generation tmp = { 0 };
	uint8_t digest[32];
	size_t size;
	int ret;

	if (!bytes || !result ||
	    length < REFFS_V4_RETAINED_GENERATION_HEADER_LEN + 1 +
			     REFFS_V4_RETAINED_GENERATION_SEAL_LEN ||
	    length > REFFS_V4_RETAINED_GENERATION_MAX_LEN)
		return -EINVAL;
	if (memcmp(bytes, generation_magic, sizeof(generation_magic)) ||
	    get_u32(bytes + 8) != 1 ||
	    get_u32(bytes + 12) != REFFS_V4_RETAINED_GENERATION_HEADER_LEN)
		return -EBADMSG;
	memcpy(tmp.store_id, bytes + 16, 16);
	memcpy(tmp.super_id, bytes + 32, 16);
	memcpy(tmp.file_id, bytes + 48, 16);
	memcpy(tmp.generation_id, bytes + 64, 16);
	memcpy(tmp.predecessor_id, bytes + 80, 16);
	tmp.inode_no = get_u64(bytes + 96);
	tmp.index = get_u64(bytes + 104);
	tmp.guard_gen = get_u32(bytes + 112);
	tmp.guard_client = get_u32(bytes + 116);
	tmp.owner_cohort = get_u64(bytes + 120);
	tmp.owner_client = get_u32(bytes + 128);
	tmp.owner_id = get_u32(bytes + 132);
	tmp.payload_id = get_u32(bytes + 136);
	tmp.algorithm = get_u32(bytes + 140);
	tmp.checksum_len = get_u32(bytes + 144);
	tmp.payload_len = get_u32(bytes + 148);
	if (tmp.checksum_len > sizeof(tmp.checksum) ||
	    tmp.payload_len > REFFS_V4_RETAINED_GENERATION_MAX_PAYLOAD)
		return -EBADMSG;
	size = REFFS_V4_RETAINED_GENERATION_HEADER_LEN + tmp.checksum_len +
	       tmp.payload_len + REFFS_V4_RETAINED_GENERATION_SEAL_LEN;
	if (size != length)
		return -EBADMSG;
	memcpy(tmp.checksum, bytes + REFFS_V4_RETAINED_GENERATION_HEADER_LEN,
	       tmp.checksum_len);
	tmp.payload = bytes + REFFS_V4_RETAINED_GENERATION_HEADER_LEN +
		      tmp.checksum_len;
	if (!generation_identity_valid(&tmp))
		return -EBADMSG;
	ret = seal(bytes, length - REFFS_V4_RETAINED_GENERATION_SEAL_LEN,
		   digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest,
			  bytes + length -
				  REFFS_V4_RETAINED_GENERATION_SEAL_LEN,
			  sizeof(digest)))
		return -EBADMSG;
	ret = generation_checksum(&tmp);
	if (ret)
		return ret == -EINVAL ? -EBADMSG : ret;
	*result = tmp;
	return 0;
}

int reffs_v4_retained_generation_join(
	const struct reffs_v4_retained_manifest *manifest, uint64_t index,
	enum reffs_v4_retained_generation_role role, const uint8_t *bytes,
	size_t length, struct reffs_v4_retained_generation *result)
{
	const struct reffs_v4_retained_row *row;
	const uint8_t *selected;
	struct reffs_v4_retained_generation tmp;
	uint32_t left = 0, right;
	int ret;

	if (!manifest || !bytes || !result ||
	    manifest->count > REFFS_V4_RETAINED_MAX_ROWS ||
	    index >= manifest->high_water || role < REFFS_V4_RETAINED_VISIBLE ||
	    role > REFFS_V4_RETAINED_PREDECESSOR)
		return -EINVAL;
	right = manifest->count;
	while (left < right) {
		uint32_t mid = left + (right - left) / 2;

		if (manifest->rows[mid].index < index)
			left = mid + 1;
		else
			right = mid;
	}
	if (left == manifest->count || manifest->rows[left].index != index)
		return -ENOENT;
	row = &manifest->rows[left];
	selected = role == REFFS_V4_RETAINED_VISIBLE   ? row->visible_id :
		   role == REFFS_V4_RETAINED_SUCCESSOR ? row->successor_id :
							 row->predecessor_id;
	if (!nonzero(selected, 16))
		return -ENOENT;
	ret = reffs_v4_retained_generation_decode(bytes, length, &tmp);
	if (ret)
		return ret;
	if (tmp.inode_no != manifest->inode_no || tmp.index != index ||
	    tmp.payload_len > manifest->nominal_stride ||
	    tmp.algorithm != manifest->checksum_algorithm ||
	    CRYPTO_memcmp(tmp.store_id, manifest->store_id, 16) ||
	    CRYPTO_memcmp(tmp.super_id, manifest->super_id, 16) ||
	    CRYPTO_memcmp(tmp.file_id, manifest->file_id, 16) ||
	    CRYPTO_memcmp(tmp.generation_id, selected, 16))
		return -EBADMSG;
	*result = tmp;
	return 0;
}
