/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Offline V4 checksum planning. No store or wire operation is performed.
 */
#ifndef _REFFS_NFS4_V4_CHECKSUM_PLAN_H
#define _REFFS_NFS4_V4_CHECKSUM_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include "nfsv42_xdr.h"
#include "nfs4/v4_retained_generation_codec.h"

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
		const chunk_guard4 *accepted_guards, size_t guard_count,
		uint32_t stored_algorithm, struct reffs_v4_checksum_entry *entries,
		size_t entry_capacity, size_t *entry_count,
		size_t *success_count);
int reffs_v4_checksum_plan_repair(const CHUNK_WRITE_REPAIR4args *args,
		const chunk_guard4 *accepted_guards, size_t guard_count,
		uint32_t stored_algorithm, struct reffs_v4_checksum_entry *entries,
		size_t entry_capacity, size_t *entry_count,
		size_t *success_count);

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
	uint32_t layout_algorithm, uint8_t *payload, size_t payload_capacity,
	struct reffs_v4_read_entry_plan *result);

#endif
