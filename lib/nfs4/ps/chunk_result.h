/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_PS_CHUNK_RESULT_H
#define _REFFS_PS_CHUNK_RESULT_H

#include <stdbool.h>
#include <stdint.h>

#include "nfsv42_xdr.h"

/* Published only for a validated NFS4_OK CHUNK_WRITE reply.  A valid
 * mixed result still requires a separate transaction discharge policy.
 */
struct ps_chunk_write_observation {
	bool valid;
	uint32_t requested_count;
	uint32_t accepted_count;
	uint32_t accepted_indices[CHUNK_MAX_CHUNKS_PER_OP];
	stable_how4 committed;
	uint8_t writeverf[8];
};

/*
 * Validate a CHUNK_WRITE NFS4_OK arm without changing storage or session
 * state.  On success, indices[0..*accepted_count) contains the requested
 * positions accepted by the DS.  Neither output changes on failure.
 *
 * This helper is deliberately not in the production write path: callers
 * must first be able to discharge an accepted subset after a mixed reply.
 */
int ps_chunk_write_result_plan(const CHUNK_WRITE4resok *ok,
			       uint32_t requested_count, uint64_t cohort_id,
			       uint32_t client_id, uint32_t first_owner_id,
			       bool allow_activation, uint32_t *indices,
			       uint32_t indices_capacity,
			       uint32_t *accepted_count);

#endif
