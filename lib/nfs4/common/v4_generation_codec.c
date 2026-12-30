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

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_generation_codec.h"

static const uint8_t generation_magic[8] = { 'F', 'F', 'V', '2',
					     'G', 'E', 'N', '4' };

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t v = 0;
	for (unsigned int i = 0; i < 4; i++)
		v = (v << 8) | p[i];
	return v;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t v = 0;
	for (unsigned int i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = (uint8_t)(value >> (24 - 8 * i));
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = (uint8_t)(value >> (56 - 8 * i));
}

static bool nonzero(const uint8_t *p, size_t length)
{
	uint8_t any = 0;
	for (size_t i = 0; i < length; i++)
		any |= p[i];
	return any != 0;
}

int reffs_v4_generation_encode(const struct reffs_v4_generation *record,
			       uint8_t *bytes, size_t capacity, size_t *length)
{
	uint8_t computed[64], *staged;
	uint32_t computed_len = 0;
	chunk_guard4 guard;
	chunk_owner4 owner;
	size_t size;
	int expected_len, ret;

	if (!record || !bytes || !length)
		return -EINVAL;
	expected_len = chunk_checksum_expected_len(record->algorithm);
	if (!nonzero(record->store_id, sizeof(record->store_id)) ||
	    !nonzero(record->super_id, sizeof(record->super_id)) ||
	    !nonzero(record->file_id, sizeof(record->file_id)) ||
	    !record->inode_no || !record->generation_id || !record->payload ||
	    !record->payload_len ||
	    record->payload_len > REFFS_V4_GENERATION_MAX_PAYLOAD ||
	    record->algorithm > CHECKSUM_ALG_SHA512 || expected_len < 0 ||
	    record->checksum_len != (uint32_t)expected_len)
		return -EINVAL;
	size = REFFS_V4_GENERATION_HEADER_LEN + record->checksum_len +
	       record->payload_len + REFFS_V4_GENERATION_SEAL_LEN;
	if (capacity < size)
		return -ENOSPC;
	guard = (chunk_guard4){ .cg_gen_id = record->guard_gen,
				.cg_client_id = record->guard_client };
	owner = (chunk_owner4){ .co_cohort_id = record->owner_cohort,
				.co_client_id = record->owner_client,
				.co_id = record->owner_id };
	ret = chunk_checksum_generation_digest(
		record->algorithm, &guard, &owner, record->payload_id,
		record->payload, record->payload_len, computed, &computed_len);
	if (ret)
		return ret;
	if (computed_len != record->checksum_len ||
	    (computed_len &&
	     CRYPTO_memcmp(computed, record->checksum, computed_len)))
		return -EBADMSG;
	staged = malloc(size);
	if (!staged)
		return -ENOMEM;
	memcpy(staged, generation_magic, sizeof(generation_magic));
	put_u32(staged + 8, 4);
	put_u32(staged + 12, 1);
	put_u32(staged + 16, REFFS_V4_GENERATION_HEADER_LEN);
	memcpy(staged + 20, record->store_id, 16);
	memcpy(staged + 36, record->super_id, 16);
	memcpy(staged + 52, record->file_id, 16);
	put_u64(staged + 68, record->inode_no);
	put_u64(staged + 76, record->index);
	put_u64(staged + 84, record->generation_id);
	put_u32(staged + 92, record->guard_gen);
	put_u32(staged + 96, record->guard_client);
	put_u64(staged + 100, record->owner_cohort);
	put_u32(staged + 108, record->owner_client);
	put_u32(staged + 112, record->owner_id);
	put_u32(staged + 116, record->payload_id);
	put_u32(staged + 120, record->payload_len);
	put_u32(staged + 124, record->algorithm);
	put_u32(staged + 128, record->checksum_len);
	memcpy(staged + REFFS_V4_GENERATION_HEADER_LEN, record->checksum,
	       record->checksum_len);
	memcpy(staged + REFFS_V4_GENERATION_HEADER_LEN + record->checksum_len,
	       record->payload, record->payload_len);
	if (!SHA256(staged, size - REFFS_V4_GENERATION_SEAL_LEN,
		    staged + size - REFFS_V4_GENERATION_SEAL_LEN)) {
		free(staged);
		return -EIO;
	}
	memcpy(bytes, staged, size);
	*length = size;
	free(staged);
	return 0;
}

int reffs_v4_generation_decode(const uint8_t *bytes, size_t length,
			       struct reffs_v4_generation *result)
{
	struct reffs_v4_generation tmp = { 0 };
	uint8_t seal[SHA256_DIGEST_LENGTH], computed[64];
	uint32_t computed_len = 0;
	chunk_guard4 guard;
	chunk_owner4 owner;
	int expected_len, ret;

	if (!bytes || !result ||
	    length < REFFS_V4_GENERATION_HEADER_LEN + 1 +
			     REFFS_V4_GENERATION_SEAL_LEN ||
	    length > REFFS_V4_GENERATION_MAX_LEN)
		return -EINVAL;
	if (memcmp(bytes, generation_magic, sizeof(generation_magic)) ||
	    get_u32(bytes + 8) != 4 || get_u32(bytes + 12) != 1 ||
	    get_u32(bytes + 16) != REFFS_V4_GENERATION_HEADER_LEN ||
	    !nonzero(bytes + 20, 16) || !nonzero(bytes + 36, 16) ||
	    !nonzero(bytes + 52, 16) || !get_u64(bytes + 68) ||
	    !get_u64(bytes + 84))
		return -EBADMSG;
	tmp.inode_no = get_u64(bytes + 68);
	tmp.index = get_u64(bytes + 76);
	tmp.generation_id = get_u64(bytes + 84);
	tmp.guard_gen = get_u32(bytes + 92);
	tmp.guard_client = get_u32(bytes + 96);
	tmp.owner_cohort = get_u64(bytes + 100);
	tmp.owner_client = get_u32(bytes + 108);
	tmp.owner_id = get_u32(bytes + 112);
	tmp.payload_id = get_u32(bytes + 116);
	tmp.payload_len = get_u32(bytes + 120);
	tmp.algorithm = get_u32(bytes + 124);
	tmp.checksum_len = get_u32(bytes + 128);
	/* The experimental Python model does not implement BLAKE3. */
	if (tmp.algorithm > CHECKSUM_ALG_SHA512 || !tmp.payload_len ||
	    tmp.payload_len > REFFS_V4_GENERATION_MAX_PAYLOAD)
		return -EBADMSG;
	expected_len = chunk_checksum_expected_len(tmp.algorithm);
	if (expected_len < 0 || tmp.checksum_len != (uint32_t)expected_len ||
	    length != REFFS_V4_GENERATION_HEADER_LEN +
			      (size_t)tmp.checksum_len + tmp.payload_len +
			      REFFS_V4_GENERATION_SEAL_LEN)
		return -EBADMSG;
	if (!SHA256(bytes, length - REFFS_V4_GENERATION_SEAL_LEN, seal) ||
	    CRYPTO_memcmp(seal, bytes + length - REFFS_V4_GENERATION_SEAL_LEN,
			  REFFS_V4_GENERATION_SEAL_LEN))
		return -EBADMSG;
	memcpy(tmp.store_id, bytes + 20, sizeof(tmp.store_id));
	memcpy(tmp.super_id, bytes + 36, sizeof(tmp.super_id));
	memcpy(tmp.file_id, bytes + 52, sizeof(tmp.file_id));
	memcpy(tmp.checksum, bytes + REFFS_V4_GENERATION_HEADER_LEN,
	       tmp.checksum_len);
	tmp.payload = bytes + REFFS_V4_GENERATION_HEADER_LEN + tmp.checksum_len;
	guard = (chunk_guard4){ .cg_gen_id = tmp.guard_gen,
				.cg_client_id = tmp.guard_client };
	owner = (chunk_owner4){ .co_cohort_id = tmp.owner_cohort,
				.co_client_id = tmp.owner_client,
				.co_id = tmp.owner_id };
	ret = chunk_checksum_generation_digest(tmp.algorithm, &guard, &owner,
					       tmp.payload_id, tmp.payload,
					       tmp.payload_len, computed,
					       &computed_len);
	if (ret || computed_len != tmp.checksum_len ||
	    (computed_len &&
	     CRYPTO_memcmp(computed, tmp.checksum, computed_len)))
		return ret == -ENOMEM ? ret : -EBADMSG;
	*result = tmp;
	return 0;
}
