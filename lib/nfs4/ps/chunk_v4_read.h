/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_PS_CHUNK_V4_READ_H
#define _REFFS_PS_CHUNK_V4_READ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfsv42_xdr.h"

struct ps_v4_read_prefix {
	uint32_t returned;
	size_t payload_bytes;
	bool eof;
};

/* Offline V4 success-prefix validation. expected_lengths has one element per
 * requested chunk. A success entry carries that many bytes; a synthetic
 * NOENT hole carries the full nominal stride and publishes the requested
 * length. Published payload bytes are packed in entry order. Optional owner
 * and guard arrays receive one element per returned entry. Output buffers
 * must not overlap the decoded response. A negative return leaves every
 * output unchanged. Per-entry errors are left to a caller's recovery policy;
 * this helper refuses to publish any part of such a prefix. A short or empty
 * success with eof false requires bounded caller continuation. */
int ps_v4_read_prefix_materialize(const CHUNK_READ4res *response,
	uint32_t requested_count, uint32_t nominal_stride,
	const uint32_t *expected_lengths, uint32_t algorithm,
	uint8_t *payload_out, size_t payload_capacity,
	chunk_owner4 *owners_out, size_t owner_capacity,
	chunk_guard4 *guards_out, size_t guard_capacity,
	struct ps_v4_read_prefix *result);

#endif
