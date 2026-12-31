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
 * an authorization to write. */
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

#endif
