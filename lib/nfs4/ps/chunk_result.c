/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdint.h>

#include "chunk_result.h"

int ps_chunk_write_result_plan(const CHUNK_WRITE4resok *ok,
			       uint32_t requested_count, uint64_t cohort_id,
			       uint32_t client_id, uint32_t first_owner_id,
			       bool allow_activation, uint32_t *indices,
			       uint32_t indices_capacity,
			       uint32_t *accepted_count)
{
	if (!ok || !accepted_count ||
	    requested_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    (requested_count &&
	     first_owner_id > UINT32_MAX - (requested_count - 1)) ||
	    ok->cwr_block_status.cwr_block_status_len != requested_count ||
	    ok->cwr_block_activated.cwr_block_activated_len !=
		    requested_count ||
	    ok->cwr_owners.cwr_owners_len != requested_count ||
	    (requested_count &&
	     (!ok->cwr_block_status.cwr_block_status_val ||
	      !ok->cwr_block_activated.cwr_block_activated_val ||
	      !ok->cwr_owners.cwr_owners_val)))
		return -EINVAL;

	uint32_t accepted = 0;
	for (uint32_t i = 0; i < requested_count; i++) {
		nfsstat4 status = ok->cwr_block_status.cwr_block_status_val[i];
		bool_t activated =
			ok->cwr_block_activated.cwr_block_activated_val[i];
		const chunk_owner4 *owner = &ok->cwr_owners.cwr_owners_val[i];

		if (owner->co_cohort_id != cohort_id ||
		    owner->co_client_id != client_id ||
		    owner->co_id != first_owner_id + i ||
		    (activated != FALSE && activated != TRUE) ||
		    (activated && (!allow_activation || status != NFS4_OK)))
			return -EINVAL;
		if (status == NFS4_OK)
			accepted++;
	}
	if (ok->cwr_count != accepted)
		return -EINVAL;
	if (accepted > indices_capacity || (accepted && !indices))
		return -ENOSPC;

	uint32_t next = 0;
	for (uint32_t i = 0; i < requested_count; i++) {
		if (ok->cwr_block_status.cwr_block_status_val[i] == NFS4_OK)
			indices[next++] = i;
	}
	*accepted_count = accepted;
	return 0;
}
