/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/sha.h>
#include <openssl/evp.h>
#include <zlib.h>

#include "blake3.h"
#include "nfs4/chunk_checksum.h"

static void put_be32(uint8_t *out, uint32_t value)
{
	out[0] = (uint8_t)(value >> 24);
	out[1] = (uint8_t)(value >> 16);
	out[2] = (uint8_t)(value >> 8);
	out[3] = (uint8_t)value;
}

static void put_be64(uint8_t *out, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		out[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint32_t get_le32(const uint8_t *data)
{
	return (uint32_t)data[0] | ((uint32_t)data[1] << 8) |
	       ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

static uint32_t checksum_crc32(const uint8_t *data, size_t len)
{
	uLong crc = crc32(0L, Z_NULL, 0);

	while (len > 0) {
		uInt count = len > UINT_MAX ? UINT_MAX : (uInt)len;

		crc = crc32(crc, data, count);
		data += count;
		len -= count;
	}
	return (uint32_t)crc;
}

/* Reflected Castagnoli polynomial, four bits per table step. */
static uint32_t checksum_crc32c_update(uint32_t crc, const uint8_t *data,
				       size_t len)
{
	static const uint32_t table[16] = {
		0x00000000, 0x105ec76f, 0x20bd8ede, 0x30e349b1,
		0x417b1dbc, 0x5125dad3, 0x61c69362, 0x7198540d,
		0x82f63b78, 0x92a8fc17, 0xa24bb5a6, 0xb21572c9,
		0xc38d26c4, 0xd3d3e1ab, 0xe330a81a, 0xf36e6f75,
	};
	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		crc = table[crc & 0xf] ^ (crc >> 4);
		crc = table[crc & 0xf] ^ (crc >> 4);
	}
	return crc;
}

static uint32_t checksum_crc32c(const uint8_t *data, size_t len)
{
	return checksum_crc32c_update(UINT32_MAX, data, len) ^ UINT32_MAX;
}

static void checksum_fletcher4(const uint8_t *data, size_t len, uint8_t *value)
{
	uint64_t a = 0;
	uint64_t b = 0;
	uint64_t c = 0;
	uint64_t d = 0;
	size_t i = 0;

	for (; len - i >= 4; i += 4) {
		a += get_le32(data + i);
		b += a;
		c += b;
		d += c;
	}
	if (i < len) {
		uint32_t tail = 0;

		for (size_t j = 0; j < len - i; j++)
			tail |= (uint32_t)data[i + j] << (j * 8);
		a += tail;
		b += a;
		c += b;
		d += c;
	}
	put_be64(value, a);
	put_be64(value + 8, b);
	put_be64(value + 16, c);
	put_be64(value + 24, d);
}

bool chunk_checksum_supported(uint32_t algorithm)
{
	return chunk_checksum_expected_len(algorithm) >= 0;
}

int chunk_checksum_compute(uint32_t algorithm, const uint8_t *data, size_t len,
			   uint8_t *value, uint32_t *value_len)
{
	int expected_len = chunk_checksum_expected_len(algorithm);
	static const uint8_t empty = 0;

	if (!value_len || expected_len < 0)
		return expected_len < 0 ? -EOPNOTSUPP : -EINVAL;
	if (len > 0 && !data)
		return -EINVAL;
	if (expected_len > 0 && !value)
		return -EINVAL;
	if (algorithm == CHECKSUM_ALG_FLETCHER4 && len % 4 != 0)
		return -EINVAL;
	if (!data)
		data = &empty;

	switch (algorithm) {
	case CHECKSUM_ALG_NONE:
		break;
	case CHECKSUM_ALG_CRC32:
		put_be32(value, checksum_crc32(data, len));
		break;
	case CHECKSUM_ALG_CRC32C:
		put_be32(value, checksum_crc32c(data, len));
		break;
	case CHECKSUM_ALG_FLETCHER4:
		checksum_fletcher4(data, len, value);
		break;
	case CHECKSUM_ALG_SHA256:
		if (!SHA256(data, len, value))
			return -EIO;
		break;
	case CHECKSUM_ALG_SHA512:
		if (!SHA512(data, len, value))
			return -EIO;
		break;
	case CHECKSUM_ALG_BLAKE3: {
		blake3_hasher hasher;

		blake3_hasher_init(&hasher);
		blake3_hasher_update(&hasher, data, len);
		blake3_hasher_finalize(&hasher, value, BLAKE3_OUT_LEN);
		break;
	}
	default:
		return -EOPNOTSUPP;
	}
	*value_len = (uint32_t)expected_len;
	return 0;
}

int chunk_checksum_compute_canonical(uint32_t algorithm, const uint8_t *data,
				     size_t len, uint8_t *value,
				     uint32_t *value_len)
{
	static const uint8_t empty = 0;

	if (algorithm != CHECKSUM_ALG_FLETCHER4)
		return chunk_checksum_compute(algorithm, data, len, value,
					      value_len);
	if (!value || !value_len || (len && !data) || len % 4 != 0)
		return -EINVAL;
	checksum_fletcher4(data ? data : &empty, len, value);
	*value_len = (uint32_t)chunk_checksum_expected_len(algorithm);
	return 0;
}

int chunk_checksum_pack_data(checksum4 *out, uint32_t algorithm,
			     const uint8_t *data, size_t len)
{
	uint8_t value[64];
	uint32_t value_len;
	int ret;

	if (!out)
		return -EINVAL;
	ret = chunk_checksum_compute(algorithm, data, len, value, &value_len);
	if (ret)
		return ret;
	return chunk_checksum_pack(out, algorithm, value, value_len);
}

int chunk_checksum_verify(const checksum4 *checksum, const uint8_t *data,
			  size_t len)
{
	uint8_t value[64];
	uint32_t value_len;
	int expected_len;
	int ret;

	if (!checksum)
		return -EINVAL;
	expected_len = chunk_checksum_expected_len(checksum->cs_algorithm);
	if (expected_len < 0 ||
	    checksum->cs_value.cs_value_len != (uint32_t)expected_len)
		return -EINVAL;
	if (expected_len > 0 && !checksum->cs_value.cs_value_val)
		return -EINVAL;
	ret = chunk_checksum_compute(checksum->cs_algorithm, data, len, value,
				     &value_len);
	if (ret)
		return ret;
	if (value_len == 0)
		return 0;
	return memcmp(value, checksum->cs_value.cs_value_val, value_len) == 0 ?
		       0 :
		       -EBADMSG;
}

static int chunk_checksum_canonical_header(
	uint32_t algorithm, const write_chunk_guard4 *request_guard,
	const chunk_guard4 *generation_guard, const chunk_owner4 *owner,
	uint32_t payload_id, uint32_t effective_len, uint8_t *out,
	size_t capacity, size_t *out_len)
{
	uint8_t header[128] = { 0 }, zero_value[64] = { 0 };
	int value_len = chunk_checksum_expected_len(algorithm);
	write_chunk_guard4 req;
	chunk_guard4 gen;
	chunk_owner4 own;
	checksum4 checksum;
	u_int id = payload_id, len = effective_len;
	u_int header_len;
	bool_t encoded;
	XDR xdr;

	if (!out_len)
		return -EINVAL;
	*out_len = 0;
	if (!owner || !out ||
	    (request_guard == NULL) == (generation_guard == NULL) ||
	    effective_len > CHUNK_MAX_PAYLOAD_BYTES || value_len < 0)
		return -EINVAL;
	if (request_guard && request_guard->cwg_check != FALSE &&
	    request_guard->cwg_check != TRUE)
		return -EINVAL;

	checksum = (checksum4){
		.cs_algorithm = algorithm,
		.cs_value = {
			.cs_value_len = (u_int)value_len,
			.cs_value_val = (char *)zero_value,
		},
	};
	own = *owner;
	xdrmem_create(&xdr, (char *)header, sizeof(header), XDR_ENCODE);
	if (request_guard) {
		req = *request_guard;
		encoded = xdr_write_chunk_guard4(&xdr, &req);
	} else {
		gen = *generation_guard;
		encoded = xdr_chunk_guard4(&xdr, &gen);
	}
	encoded = encoded && xdr_chunk_owner4(&xdr, &own) &&
		  xdr_u_int(&xdr, &id) && xdr_u_int(&xdr, &len) &&
		  xdr_checksum4(&xdr, &checksum);
	header_len = xdr_getpos(&xdr);
	xdr_destroy(&xdr);
	if (!encoded)
		return -EIO;
	if (capacity < header_len)
		return -ENOSPC;
	memcpy(out, header, header_len);
	*out_len = header_len;
	return 0;
}

static int chunk_checksum_canonical_input(
	uint32_t algorithm, const write_chunk_guard4 *request_guard,
	const chunk_guard4 *generation_guard, const chunk_owner4 *owner,
	uint32_t payload_id, const uint8_t *payload, uint32_t effective_len,
	uint8_t *out, size_t capacity, size_t *out_len)
{
	uint8_t header[128];
	size_t header_len;
	int ret;

	if (!out_len)
		return -EINVAL;
	*out_len = 0;
	if (!out || (effective_len && !payload))
		return -EINVAL;
	ret = chunk_checksum_canonical_header(algorithm, request_guard,
					      generation_guard, owner,
					      payload_id, effective_len, header,
					      sizeof(header), &header_len);
	if (ret)
		return ret;
	if (capacity < header_len || capacity - header_len < effective_len)
		return -ENOSPC;
	/* Move payload first so an overlapping caller buffer is safe. */
	if (effective_len)
		memmove(out + header_len, payload, effective_len);
	memcpy(out, header, header_len);
	*out_len = header_len + effective_len;
	return 0;
}

int chunk_checksum_request_input(uint32_t algorithm,
				 const write_chunk_guard4 *guard,
				 const chunk_owner4 *owner, uint32_t payload_id,
				 const uint8_t *payload, uint32_t effective_len,
				 uint8_t *out, size_t capacity, size_t *out_len)
{
	return chunk_checksum_canonical_input(algorithm, guard, NULL, owner,
					      payload_id, payload,
					      effective_len, out, capacity,
					      out_len);
}

int chunk_checksum_generation_input(uint32_t algorithm,
				    const chunk_guard4 *guard,
				    const chunk_owner4 *owner,
				    uint32_t payload_id, const uint8_t *payload,
				    uint32_t effective_len, uint8_t *out,
				    size_t capacity, size_t *out_len)
{
	return chunk_checksum_canonical_input(algorithm, NULL, guard, owner,
					      payload_id, payload,
					      effective_len, out, capacity,
					      out_len);
}

static int chunk_checksum_canonical_digest(
	uint32_t algorithm, const write_chunk_guard4 *request_guard,
	const chunk_guard4 *generation_guard, const chunk_owner4 *owner,
	uint32_t payload_id, const uint8_t *payload, uint32_t effective_len,
	uint8_t *value, uint32_t *value_len)
{
	uint8_t header[128], computed[64] = { 0 };
	size_t header_len;
	int expected_len, ret;

	if (!value_len || (effective_len && !payload))
		return -EINVAL;
	expected_len = chunk_checksum_expected_len(algorithm);
	if (expected_len < 0)
		return -EOPNOTSUPP;
	if (expected_len && !value)
		return -EINVAL;
	ret = chunk_checksum_canonical_header(algorithm, request_guard,
					      generation_guard, owner,
					      payload_id, effective_len, header,
					      sizeof(header), &header_len);
	if (ret)
		return ret;
	switch (algorithm) {
	case CHECKSUM_ALG_NONE:
		break;
	case CHECKSUM_ALG_CRC32: {
		uLong crc = crc32(0L, Z_NULL, 0);

		crc = crc32(crc, header, (uInt)header_len);
		if (effective_len)
			crc = crc32(crc, payload, effective_len);
		put_be32(computed, (uint32_t)crc);
		break;
	}
	case CHECKSUM_ALG_CRC32C: {
		uint32_t crc =
			checksum_crc32c_update(UINT32_MAX, header, header_len);

		crc = checksum_crc32c_update(crc, payload, effective_len);
		put_be32(computed, crc ^ UINT32_MAX);
		break;
	}
	case CHECKSUM_ALG_FLETCHER4: {
		uint64_t a = 0, b = 0, c = 0, d = 0;

		if ((header_len | effective_len) & 3)
			return -EINVAL;
		for (size_t i = 0; i < header_len; i += 4) {
			a += get_le32(header + i);
			b += a;
			c += b;
			d += c;
		}
		for (size_t i = 0; i < effective_len; i += 4) {
			a += get_le32(payload + i);
			b += a;
			c += b;
			d += c;
		}
		put_be64(computed, a);
		put_be64(computed + 8, b);
		put_be64(computed + 16, c);
		put_be64(computed + 24, d);
		break;
	}
	case CHECKSUM_ALG_SHA256:
	case CHECKSUM_ALG_SHA512: {
		const EVP_MD *md = algorithm == CHECKSUM_ALG_SHA256 ?
					   EVP_sha256() :
					   EVP_sha512();
		EVP_MD_CTX *ctx = EVP_MD_CTX_new();
		unsigned int digest_len = 0;

		if (!ctx)
			return -ENOMEM;
		ret = EVP_DigestInit_ex(ctx, md, NULL) &&
		      EVP_DigestUpdate(ctx, header, header_len) &&
		      (!effective_len ||
		       EVP_DigestUpdate(ctx, payload, effective_len)) &&
		      EVP_DigestFinal_ex(ctx, computed, &digest_len);
		EVP_MD_CTX_free(ctx);
		if (!ret || digest_len != (unsigned int)expected_len)
			return -EIO;
		break;
	}
	case CHECKSUM_ALG_BLAKE3: {
		blake3_hasher hasher;

		blake3_hasher_init(&hasher);
		blake3_hasher_update(&hasher, header, header_len);
		if (effective_len)
			blake3_hasher_update(&hasher, payload, effective_len);
		blake3_hasher_finalize(&hasher, computed, BLAKE3_OUT_LEN);
		break;
	}
	default:
		return -EOPNOTSUPP;
	}
	if (expected_len)
		memcpy(value, computed, (size_t)expected_len);
	*value_len = (uint32_t)expected_len;
	return 0;
}

int chunk_checksum_request_digest(uint32_t algorithm,
				  const write_chunk_guard4 *guard,
				  const chunk_owner4 *owner,
				  uint32_t payload_id, const uint8_t *payload,
				  uint32_t effective_len, uint8_t *value,
				  uint32_t *value_len)
{
	return chunk_checksum_canonical_digest(algorithm, guard, NULL, owner,
					       payload_id, payload,
					       effective_len, value, value_len);
}

int chunk_checksum_generation_digest(
	uint32_t algorithm, const chunk_guard4 *guard,
	const chunk_owner4 *owner, uint32_t payload_id, const uint8_t *payload,
	uint32_t effective_len, uint8_t *value, uint32_t *value_len)
{
	return chunk_checksum_canonical_digest(algorithm, NULL, guard, owner,
					       payload_id, payload,
					       effective_len, value, value_len);
}

static int chunk_checksum_canonical_verify(
	const checksum4 *checksum, const write_chunk_guard4 *request_guard,
	const chunk_guard4 *generation_guard, const chunk_owner4 *owner,
	uint32_t payload_id, const uint8_t *payload, uint32_t effective_len)
{
	uint8_t computed[64];
	uint32_t computed_len;
	int expected_len, ret;

	if (!checksum)
		return -EINVAL;
	expected_len = chunk_checksum_expected_len(checksum->cs_algorithm);
	if (expected_len < 0 ||
	    checksum->cs_value.cs_value_len != (uint32_t)expected_len ||
	    (expected_len && !checksum->cs_value.cs_value_val))
		return -EINVAL;
	ret = chunk_checksum_canonical_digest(
		checksum->cs_algorithm, request_guard, generation_guard, owner,
		payload_id, payload, effective_len, computed, &computed_len);
	if (ret)
		return ret;
	if (!computed_len)
		return 0;
	/* Integrity check, not a MAC. */
	return memcmp(computed, checksum->cs_value.cs_value_val, computed_len) ?
		       -EBADMSG :
		       0;
}

int chunk_checksum_request_verify(const checksum4 *checksum,
				  const write_chunk_guard4 *guard,
				  const chunk_owner4 *owner,
				  uint32_t payload_id, const uint8_t *payload,
				  uint32_t effective_len)
{
	return chunk_checksum_canonical_verify(checksum, guard, NULL, owner,
					       payload_id, payload,
					       effective_len);
}

int chunk_checksum_generation_verify(const checksum4 *checksum,
				     const chunk_guard4 *guard,
				     const chunk_owner4 *owner,
				     uint32_t payload_id,
				     const uint8_t *payload,
				     uint32_t effective_len)
{
	return chunk_checksum_canonical_verify(checksum, NULL, guard, owner,
					       payload_id, payload,
					       effective_len);
}

static int chunk_checksum_request_entry_verify(
	const write_chunk_guard4 *guard, uint64_t cohort_id, uint32_t client_id,
	const uint32_t *co_ids, uint32_t nco_ids, uint32_t payload_id,
	uint32_t chunk_size, const checksum4 *checksums, uint32_t nchecksums,
	const char *chunks, uint32_t chunks_len, uint32_t index)
{
	chunk_owner4 owner;
	uint32_t nchunks, effective_len;
	size_t offset;

	if (!guard || !co_ids || !checksums || !chunks || !chunk_size ||
	    chunk_size > CHUNK_MAX_PAYLOAD_BYTES || !chunks_len ||
	    chunks_len > CHUNK_MAX_PAYLOAD_BYTES)
		return -EINVAL;
	nchunks = chunks_len / chunk_size + (chunks_len % chunk_size != 0);
	if (nchunks > CHUNK_MAX_CHUNKS_PER_OP || nco_ids != nchunks ||
	    nchecksums != nchunks || index >= nchunks)
		return -EINVAL;
	for (uint32_t i = 0; i < nco_ids; i++)
		for (uint32_t j = i + 1; j < nco_ids; j++)
			if (co_ids[i] == co_ids[j])
				return -EINVAL;
	offset = (size_t)index * chunk_size;
	effective_len = chunks_len - offset;
	if (effective_len > chunk_size)
		effective_len = chunk_size;
	owner = (chunk_owner4){
		.co_cohort_id = cohort_id,
		.co_client_id = client_id,
		.co_id = co_ids[index],
	};
	return chunk_checksum_request_verify(&checksums[index], guard, &owner,
					     payload_id,
					     (const uint8_t *)chunks + offset,
					     effective_len);
}

int chunk_checksum_write_entry_verify(const CHUNK_WRITE4args *args,
				      uint32_t index)
{
	if (!args)
		return -EINVAL;
	return chunk_checksum_request_entry_verify(
		&args->cwa_guard, args->cwa_cohort_id, args->cwa_client_id,
		args->cwa_co_ids.cwa_co_ids_val,
		args->cwa_co_ids.cwa_co_ids_len, args->cwa_payload_id,
		args->cwa_chunk_size, args->cwa_checksums.cwa_checksums_val,
		args->cwa_checksums.cwa_checksums_len,
		args->cwa_chunks.cwa_chunks_val,
		args->cwa_chunks.cwa_chunks_len, index);
}

int chunk_checksum_repair_entry_verify(const CHUNK_WRITE_REPAIR4args *args,
				       uint32_t index)
{
	write_chunk_guard4 unchecked = { .cwg_check = FALSE };

	if (!args)
		return -EINVAL;
	return chunk_checksum_request_entry_verify(
		&unchecked, args->cwra_cohort_id, args->cwra_client_id,
		args->cwra_co_ids.cwra_co_ids_val,
		args->cwra_co_ids.cwra_co_ids_len, args->cwra_payload_id,
		args->cwra_chunk_size, args->cwra_checksums.cwra_checksums_val,
		args->cwra_checksums.cwra_checksums_len,
		args->cwra_chunks.cwra_chunks_val,
		args->cwra_chunks.cwra_chunks_len, index);
}

int chunk_checksum_read_entry_verify(const read_chunk4 *entry,
				     uint32_t nominal_len)
{
	int ret;

	if (!entry ||
	    (entry->cr_status != NFS4_OK &&
	     entry->cr_status != NFS4ERR_NOENT) ||
	    !nominal_len || nominal_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    entry->cr_chunk.cr_chunk_len != entry->cr_effective_len ||
	    entry->cr_effective_len > nominal_len ||
	    (entry->cr_effective_len && !entry->cr_chunk.cr_chunk_val))
		return -EINVAL;
	ret = chunk_checksum_generation_verify(
		&entry->cr_checksum, &entry->cr_guard, &entry->cr_owner,
		entry->cr_payload_id,
		(const uint8_t *)entry->cr_chunk.cr_chunk_val,
		entry->cr_effective_len);
	if (ret)
		return ret;
	if (entry->cr_status == NFS4ERR_NOENT) {
		if (entry->cr_effective_len != nominal_len ||
		    entry->cr_owner.co_cohort_id ||
		    entry->cr_owner.co_client_id || entry->cr_owner.co_id ||
		    entry->cr_guard.cg_gen_id || entry->cr_guard.cg_client_id ||
		    entry->cr_payload_id)
			return -EINVAL;
		for (uint32_t i = 0; i < nominal_len; i++)
			if (entry->cr_chunk.cr_chunk_val[i])
				return -EINVAL;
	}
	return 0;
}
