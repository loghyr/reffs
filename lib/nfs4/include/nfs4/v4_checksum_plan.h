/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Offline V4 checksum planning. No store or wire operation is performed.
 */
#ifndef _REFFS_NFS4_V4_CHECKSUM_PLAN_H
#define _REFFS_NFS4_V4_CHECKSUM_PLAN_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#include "nfsv42_xdr.h"
#include "nfs4/v4_retained_generation_codec.h"

struct reffs_v4_request_checksum {
	uint32_t algorithm;
	uint32_t value_len;
	uint8_t value[64];
};

/* Plan the canonical per-chunk request checksums without changing XDR args.
 * The caller converts successful entries to checksum4 for a selected V4
 * route. No current V3 wire caller uses this helper. On failure, entries
 * and *entry_count are unchanged. An empty payload publishes count zero. */
int reffs_v4_checksum_plan_request(const CHUNK_WRITE4args *args,
				   uint32_t algorithm,
				   struct reffs_v4_request_checksum *entries,
				   size_t entry_capacity, size_t *entry_count);

/* CHUNK_WRITE_REPAIR has no guard field. Its canonical request form uses
 * cwg_check=FALSE, with the same geometry and publication rules. */
int reffs_v4_checksum_plan_repair_request(
	const CHUNK_WRITE_REPAIR4args *args, uint32_t algorithm,
	struct reffs_v4_request_checksum *entries, size_t entry_capacity,
	size_t *entry_count);

struct reffs_v4_checksum_entry {
	nfsstat4 status;
	chunk_owner4 owner;
	chunk_guard4 assigned_guard;
	uint32_t effective_len;
	uint32_t stored_checksum_len;
	uint8_t stored_checksum[64];
};

/* The caller supplies guards already accepted by a separate authority.
 * A zero return publishes exactly nchunks entries and success_count.
 * Any negative return leaves all caller outputs untouched. A request
 * checksum mismatch is a successful plan with NFS4ERR_IO for that entry;
 * no stored digest is published for that entry. An absent checksum array
 * still produces stored-generation digests. This is not a wire result or
 * an authorization to write. An empty payload is a successful zero-entry
 * plan and permits NULL entry, guard, owner-ID and payload arrays. */
int reffs_v4_checksum_plan_write(const CHUNK_WRITE4args *args,
				 const chunk_guard4 *accepted_guards,
				 size_t guard_count, uint32_t stored_algorithm,
				 struct reffs_v4_checksum_entry *entries,
				 size_t entry_capacity, size_t *entry_count,
				 size_t *success_count);
int reffs_v4_checksum_plan_repair(const CHUNK_WRITE_REPAIR4args *args,
				  const chunk_guard4 *accepted_guards,
				  size_t guard_count, uint32_t stored_algorithm,
				  struct reffs_v4_checksum_entry *entries,
				  size_t entry_capacity, size_t *entry_count,
				  size_t *success_count);

/* Compare one validated WRITE request entry to a joined immutable successor.
 * The caller must separately establish the selected root and assigned guard.
 * A malformed request returns -EINVAL; a checksum or generation mismatch
 * returns -EBADMSG. This neither publishes a generation nor admits I/O. */
int reffs_v4_checksum_write_generation_match(
	const CHUNK_WRITE4args *args, uint32_t position,
	const chunk_guard4 *assigned_guard,
	const struct reffs_v4_retained_generation *joined);

/* A caller holding the request and selected manifest stable may validate
 * the complete request once, then compare each selected successor. The
 * standalone comparator above performs the same validation for one entry. */
struct reffs_v4_write_request_check {
	const CHUNK_WRITE4args *args;
	uint32_t count;
	uint32_t algorithm;
};

int reffs_v4_checksum_write_request_check(
	const CHUNK_WRITE4args *args, uint32_t algorithm,
	struct reffs_v4_write_request_check *checked);
int reffs_v4_checksum_write_generation_match_checked(
	const struct reffs_v4_write_request_check *checked, uint32_t position,
	const chunk_guard4 *assigned_guard,
	const struct reffs_v4_retained_generation *joined);

struct reffs_v4_write_result_entry {
	nfsstat4 status;
	bool activated;
	chunk_owner4 owner;
};

/* Materialize post-store outcomes, not checksum preflight predictions. The
 * caller must supply one entry per requested chunk and a store-issued
 * stability/verifier pair. The response budget covers this operation's XDR
 * result; the COMPOUND caller must account for its other bytes separately
 * and call the size preflight below before any storage mutation. The
 * preflight's -EMSGSIZE maps to operation-wide REP_TOO_BIG with the void
 * error arm. A negative materialization result leaves *result untouched;
 * it never changes a completed store outcome into a protocol error. Free
 * each successful materialized result below. */
int reffs_v4_checksum_plan_write_wire_budget(size_t count,
					     uint64_t response_budget);
int reffs_v4_checksum_plan_write_wire(
	const struct reffs_v4_write_result_entry *entries, size_t count,
	stable_how4 requested, stable_how4 committed,
	const uint8_t verifier[NFS4_VERIFIER_SIZE], uint64_t response_budget,
	CHUNK_WRITE4res *result);
void reffs_v4_checksum_plan_write_wire_free(CHUNK_WRITE4res *result);

struct reffs_v4_read_entry_plan {
	nfsstat4 status;
	chunk_owner4 owner;
	chunk_guard4 current_guard;
	uint32_t payload_id;
	const uint8_t *payload; /* borrowed from joined record or caller buffer */
	uint32_t effective_len;
	uint32_t response_checksum_len;
	uint8_t response_checksum[64];
};

/* The caller must join the immutable record to its selected V4 root first.
 * This helper rechecks its stored checksum, then computes a distinct response
 * digest using the guard that will actually be transmitted. It never reads
 * storage, assigns a guard, or changes the retained record. */
int reffs_v4_checksum_plan_read_generation(
	const struct reffs_v4_retained_generation *joined,
	const chunk_guard4 *current_guard, uint32_t layout_algorithm,
	struct reffs_v4_read_entry_plan *result);

/* Plan one synthetic hole. -EMSGSIZE means its nominal stride exceeds the
 * fixed protocol payload ceiling; a wire caller must return operation-wide
 * NFS4ERR_REP_TOO_BIG with the void arm if this is the first outstanding
 * entry. This helper never shortens the hole. On failure, result and the
 * caller's payload buffer are unchanged. Session reply budgeting remains the
 * caller's responsibility. */
int reffs_v4_checksum_plan_read_hole(uint32_t nominal_len,
				     uint32_t layout_algorithm,
				     uint8_t *payload, size_t payload_capacity,
				     struct reffs_v4_read_entry_plan *result);

struct reffs_v4_read_prefix_plan {
	nfsstat4 status;
	uint32_t count;
	bool eof;
	uint64_t payload_bytes;
	uint64_t encoded_bytes; /* includes caller-measured empty COMPOUND reply */
};

/* Select an ordered prefix of already verified read entries. The caller
 * supplies the exact encoded size of the empty successful COMPOUND reply and
 * the negotiated response limit (UINT64_MAX when there is no session cap).
 * Each entry adds its fixed read_chunk4 XDR fields, checksum value and padded
 * payload. An available_count of zero below high_water is a valid no-progress
 * success; the caller must arrange bounded continuation. The first entry that
 * cannot fit produces operation-wide NFS4ERR_REP_TOO_BIG with no result array.
 * This helper does no I/O, encoding, or wire dispatch. Malformed input returns
 * -EINVAL for an inspected entry and leaves *result unchanged. */
int reffs_v4_checksum_plan_read_prefix(
	const struct reffs_v4_read_entry_plan *entries, size_t available_count,
	uint64_t offset, uint32_t requested_count, uint64_t high_water,
	uint32_t layout_algorithm, uint64_t empty_response_bytes,
	uint64_t response_limit, struct reffs_v4_read_prefix_plan *result);

/* Offline materialization of a selected prefix into an independently owned
 * CHUNK_READ4res. The caller-measured empty successful COMPOUND size must
 * include the 12-byte empty CHUNK_READ result. The actual XDR result delta
 * must equal the prefix's encoded-byte delta. Each response checksum is
 * reverified against the copied payload and transmitted metadata. A
 * REP_TOO_BIG prefix produces only the status, with no success-arm array.
 * cr_locked is zero because this offline plan has no lock-custody input.
 * The caller keeps the input entries and payloads stable through the call.
 * Refusal leaves *result unchanged; free every successful result below. */
int reffs_v4_checksum_plan_read_wire(
	const struct reffs_v4_read_prefix_plan *prefix,
	const struct reffs_v4_read_entry_plan *entries,
	uint32_t layout_algorithm, uint64_t empty_response_bytes,
	CHUNK_READ4res *result);
void reffs_v4_checksum_plan_read_wire_free(CHUNK_READ4res *result);

#endif
