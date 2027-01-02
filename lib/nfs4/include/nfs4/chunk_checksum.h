/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Helpers for the wire checksum4 type carried by CHUNK_WRITE,
 * CHUNK_WRITE_REPAIR, and CHUNK_READ.
 *
 * Integer results use network byte order.  Hash results use their
 * algorithm-defined byte sequence.
 */

#ifndef _REFFS_NFS4_CHUNK_CHECKSUM_H
#define _REFFS_NFS4_CHUNK_CHECKSUM_H

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "nfsv42_xdr.h"

/*
 * Decode a checksum4 carrying CRC32.  Returns NFS4_OK and sets
 * *out_crc on success; returns NFS4ERR_INVAL if the algorithm is
 * not CHECKSUM_ALG_CRC32 or the value length is not 4.
 */
static inline nfsstat4 chunk_checksum_unpack_crc32(const checksum4 *cs,
						   uint32_t *out_crc)
{
	if (cs->cs_algorithm != CHECKSUM_ALG_CRC32)
		return NFS4ERR_INVAL;
	if (cs->cs_value.cs_value_len != 4 || cs->cs_value.cs_value_val == NULL)
		return NFS4ERR_INVAL;
	const uint8_t *v = (const uint8_t *)cs->cs_value.cs_value_val;

	*out_crc = ((uint32_t)v[0] << 24) | ((uint32_t)v[1] << 16) |
		   ((uint32_t)v[2] << 8) | (uint32_t)v[3];
	return NFS4_OK;
}

/*
 * Encode a CRC32 into a checksum4.  Allocates a 4-byte cs_value
 * buffer; release is handled by the XDR free path on the response
 * side, or by the caller on the request side (since the caller
 * owns the request struct).  Returns 0 on success, -ENOMEM on
 * allocation failure.
 */
static inline int chunk_checksum_pack_crc32(checksum4 *out, uint32_t crc)
{
	uint8_t *buf = calloc(1, 4);

	if (!buf)
		return -ENOMEM;
	buf[0] = (uint8_t)(crc >> 24);
	buf[1] = (uint8_t)(crc >> 16);
	buf[2] = (uint8_t)(crc >> 8);
	buf[3] = (uint8_t)(crc);
	out->cs_algorithm = CHECKSUM_ALG_CRC32;
	out->cs_value.cs_value_len = 4;
	out->cs_value.cs_value_val = (char *)buf;
	return 0;
}

/*
 * Return the registered cs_value byte length for the named algorithm,
 * or -1 for unknown algorithms.  Used by step-8 wire-validation in
 * CHUNK_WRITE to reject malformed inputs before any compute-side work
 * (the algorithms whose value length is not the IANA-registered size
 * are by definition not the algorithm they claim to be).
 *
 * BLAKE3 produces variable-length output; reffs locks to the default
 * 32 bytes per the spec recommendation.  Future deployments wanting
 * longer outputs need a second canonical length here.
 */
static inline int chunk_checksum_expected_len(uint32_t algorithm)
{
	switch (algorithm) {
	case CHECKSUM_ALG_NONE:
		return 0;
	case CHECKSUM_ALG_CRC32:
		return 4;
	case CHECKSUM_ALG_CRC32C:
		return 4;
	case CHECKSUM_ALG_FLETCHER4:
		return 32;
	case CHECKSUM_ALG_SHA256:
		return 32;
	case CHECKSUM_ALG_SHA512:
		return 64;
	case CHECKSUM_ALG_BLAKE3:
		return 32;
	default:
		return -1;
	}
}

bool chunk_checksum_supported(uint32_t algorithm);

int chunk_checksum_compute(uint32_t algorithm, const uint8_t *data, size_t len,
			   uint8_t *value, uint32_t *value_len);

/* Apply a registered algorithm to already constructed canonical bytes.
 * The current Fletcher4 registration requires a multiple-of-four input;
 * this entry point rejects a partial word instead of padding it. */
int chunk_checksum_compute_canonical(uint32_t algorithm, const uint8_t *data,
				     size_t len, uint8_t *value,
				     uint32_t *value_len);

int chunk_checksum_pack_data(checksum4 *out, uint32_t algorithm,
			     const uint8_t *data, size_t len);

int chunk_checksum_verify(const checksum4 *checksum, const uint8_t *data,
			  size_t len);

/* Construct the split Chunks draft's canonical checksum input in a
 * caller-owned buffer. The generation form also applies to a read
 * response when guard is the transmitted cr_guard. These are pure
 * encoders; they do not change current wire or retained checksum use.
 * On failure, *out_len is zero and out is unchanged. */
int chunk_checksum_request_input(uint32_t algorithm,
				 const write_chunk_guard4 *guard,
				 const chunk_owner4 *owner, uint32_t payload_id,
				 const uint8_t *payload, uint32_t effective_len,
				 uint8_t *out, size_t capacity,
				 size_t *out_len);
int chunk_checksum_generation_input(uint32_t algorithm,
				    const chunk_guard4 *guard,
				    const chunk_owner4 *owner,
				    uint32_t payload_id, const uint8_t *payload,
				    uint32_t effective_len, uint8_t *out,
				    size_t capacity, size_t *out_len);

/* Compute the same canonical checksum without a payload-sized input copy.
 * The generation form also covers a response using its transmitted guard.
 * These pure helpers do not select a retained format or change wire callers.
 * On failure, value and *value_len are unchanged. */
int chunk_checksum_request_digest(uint32_t algorithm,
				  const write_chunk_guard4 *guard,
				  const chunk_owner4 *owner,
				  uint32_t payload_id, const uint8_t *payload,
				  uint32_t effective_len, uint8_t *value,
				  uint32_t *value_len);
int chunk_checksum_generation_digest(
	uint32_t algorithm, const chunk_guard4 *guard,
	const chunk_owner4 *owner, uint32_t payload_id, const uint8_t *payload,
	uint32_t effective_len, uint8_t *value, uint32_t *value_len);

/* Pure canonical comparisons for a request checksum or a retained
 * generation/read response checksum.  Callers select the coverage format;
 * these helpers do not change the current V3 payload-only wire path.
 * Return -EINVAL for malformed checksum shape and -EBADMSG for a mismatch. */
int chunk_checksum_request_verify(const checksum4 *checksum,
				  const write_chunk_guard4 *guard,
				  const chunk_owner4 *owner,
				  uint32_t payload_id, const uint8_t *payload,
				  uint32_t effective_len);
int chunk_checksum_generation_verify(const checksum4 *checksum,
				     const chunk_guard4 *guard,
				     const chunk_owner4 *owner,
				     uint32_t payload_id,
				     const uint8_t *payload,
				     uint32_t effective_len);

/* Bind canonical comparisons to decoded CHUNK entry fields.  These pure
 * helpers do not select canonical coverage for current V3 callers. */
int chunk_checksum_write_entry_verify(const CHUNK_WRITE4args *args,
				      uint32_t index);
int chunk_checksum_repair_entry_verify(const CHUNK_WRITE_REPAIR4args *args,
				       uint32_t index);
int chunk_checksum_read_entry_verify(const read_chunk4 *entry,
				     uint32_t nominal_len);

/*
 * Encode an arbitrary algorithm + raw value bytes into a checksum4.
 * Allocates a fresh cs_value buffer of `len` bytes.  Caller-owned on
 * the request side; XDR-free-owned on the response side.  Returns 0
 * on success, -ENOMEM on allocation failure, -EINVAL if len > 0 and
 * value is NULL.
 */
static inline int chunk_checksum_pack(checksum4 *out, uint32_t algorithm,
				      const uint8_t *value, uint32_t len)
{
	if (len > 0 && value == NULL)
		return -EINVAL;
	uint8_t *buf = NULL;

	if (len > 0) {
		buf = calloc(1, len);
		if (!buf)
			return -ENOMEM;
		memcpy(buf, value, len);
	}
	out->cs_algorithm = algorithm;
	out->cs_value.cs_value_len = len;
	out->cs_value.cs_value_val = (char *)buf;
	return 0;
}

#endif /* _REFFS_NFS4_CHUNK_CHECKSUM_H */
