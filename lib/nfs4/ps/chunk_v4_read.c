/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <string.h>

#include "nfs4/chunk_checksum.h"
#include "chunk_v4_read.h"

int ps_v4_read_prefix_materialize(
	const CHUNK_READ4res *response, uint32_t requested_count,
	uint32_t nominal_stride, const uint32_t *expected_lengths,
	uint32_t algorithm, uint8_t *payload_out, size_t payload_capacity,
	chunk_owner4 *owners_out, size_t owner_capacity,
	chunk_guard4 *guards_out, size_t guard_capacity,
	struct ps_v4_read_prefix *result)
{
	const CHUNK_READ4resok *ok;
	uint32_t got;
	size_t published = 0;
	uint64_t aggregate = 0;
	int ret;

	if (!response || !result)
		return -EINVAL;
	if (response->crr_status != NFS4_OK)
		return -EREMOTEIO;
	if (!nominal_stride || nominal_stride > CHUNK_MAX_PAYLOAD_BYTES ||
	    requested_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    (requested_count && !expected_lengths) ||
	    chunk_checksum_expected_len(algorithm) < 0)
		return -EINVAL;
	ok = &response->CHUNK_READ4res_u.crr_resok4;
	got = ok->crr_chunks.crr_chunks_len;
	if ((ok->crr_eof != FALSE && ok->crr_eof != TRUE) ||
	    got > requested_count ||
	    (got && (!ok->crr_chunks.crr_chunks_val || !payload_out)) ||
	    (owners_out && owner_capacity < got) ||
	    (guards_out && guard_capacity < got))
		return -EINVAL;
	for (uint32_t i = 0; i < requested_count; i++)
		if (!expected_lengths[i] ||
		    expected_lengths[i] > nominal_stride)
			return -EINVAL;
	for (uint32_t i = 0; i < got; i++) {
		const read_chunk4 *entry = &ok->crr_chunks.crr_chunks_val[i];
		uint32_t length = expected_lengths[i];
		bool hole = entry->cr_status == NFS4ERR_NOENT;

		if (entry->cr_status != NFS4_OK && !hole)
			return -EREMOTEIO;
		if (entry->cr_checksum.cs_algorithm != algorithm ||
		    entry->cr_effective_len != (hole ? nominal_stride : length))
			return -EINVAL;
		ret = chunk_checksum_read_entry_verify(entry, nominal_stride);
		if (ret)
			return ret;
		aggregate += entry->cr_chunk.cr_chunk_len;
		if (aggregate > CHUNK_MAX_PAYLOAD_BYTES)
			return -EMSGSIZE;
		if (length > payload_capacity - published)
			return -ENOSPC;
		published += length;
	}
	published = 0;
	for (uint32_t i = 0; i < got; i++) {
		const read_chunk4 *entry = &ok->crr_chunks.crr_chunks_val[i];
		uint32_t length = expected_lengths[i];

		memcpy(payload_out + published, entry->cr_chunk.cr_chunk_val,
		       length);
		if (owners_out)
			owners_out[i] = entry->cr_owner;
		if (guards_out)
			guards_out[i] = entry->cr_guard;
		published += length;
	}
	*result = (struct ps_v4_read_prefix){
		.returned = got,
		.payload_bytes = published,
		.eof = ok->crr_eof,
	};
	return 0;
}

int ps_v4_read_next_plan(uint64_t request_offset, uint32_t requested_count,
			 const struct ps_v4_read_prefix *prefix,
			 struct ps_v4_read_next *next)
{
	struct ps_v4_read_next staged;

	if (!prefix || !next || requested_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    prefix->returned > requested_count ||
	    (requested_count &&
	     request_offset > UINT64_MAX - (requested_count - 1)))
		return -EINVAL;
	if (prefix->returned == requested_count || prefix->eof) {
		staged = (struct ps_v4_read_next){
			.action = PS_V4_READ_DONE,
			.offset = request_offset,
			.remaining = 0,
		};
	} else if (!prefix->returned) {
		staged = (struct ps_v4_read_next){
			.action = PS_V4_READ_WAIT,
			.offset = request_offset,
			.remaining = requested_count,
		};
	} else {
		staged = (struct ps_v4_read_next){
			.action = PS_V4_READ_CONTINUE,
			.offset = request_offset + prefix->returned,
			.remaining = requested_count - prefix->returned,
		};
	}
	*next = staged;
	return 0;
}
