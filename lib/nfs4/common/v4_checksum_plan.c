/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_checksum_plan.h"

struct request_view {
	const write_chunk_guard4 *guard;
	uint64_t offset;
	stable_how4 stable;
	uint32_t flags;
	uint64_t cohort_id;
	uint32_t client_id;
	const uint32_t *co_ids;
	uint32_t co_ids_len;
	uint32_t payload_id;
	uint32_t chunk_size;
	const checksum4 *checksums;
	uint32_t checksums_len;
	const uint8_t *payload;
	uint32_t payload_len;
};

int reffs_v4_checksum_plan_request(const CHUNK_WRITE4args *args,
				   uint32_t algorithm,
				   struct reffs_v4_request_checksum *entries,
				   size_t entry_capacity, size_t *entry_count)
{
	struct reffs_v4_request_checksum *staged;
	uint32_t n, len;
	int ret;

	if (!args || !entry_count ||
	    chunk_checksum_expected_len(algorithm) < 0 ||
	    !args->cwa_client_id || args->cwa_client_id == UINT32_MAX ||
	    (args->cwa_guard.cwg_check != FALSE &&
	     args->cwa_guard.cwg_check != TRUE) ||
	    args->cwa_stable < UNSTABLE4 || args->cwa_stable > FILE_SYNC4 ||
	    (args->cwa_flags & ~CHUNK_WRITE_FLAGS_ACTIVATE_IF_EMPTY) ||
	    !args->cwa_chunk_size ||
	    args->cwa_chunk_size > CHUNK_MAX_PAYLOAD_BYTES ||
	    args->cwa_chunks.cwa_chunks_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    (args->cwa_chunks.cwa_chunks_len &&
	     !args->cwa_chunks.cwa_chunks_val) ||
	    args->cwa_checksums.cwa_checksums_len ||
	    args->cwa_checksums.cwa_checksums_val)
		return -EINVAL;
	n = args->cwa_chunks.cwa_chunks_len / args->cwa_chunk_size +
	    (args->cwa_chunks.cwa_chunks_len % args->cwa_chunk_size != 0);
	if (n > CHUNK_MAX_CHUNKS_PER_OP ||
	    (n && args->cwa_offset > UINT64_MAX - (uint64_t)(n - 1)) ||
	    args->cwa_co_ids.cwa_co_ids_len != n ||
	    (n && (!args->cwa_co_ids.cwa_co_ids_val || !entries)) ||
	    entry_capacity < n)
		return -EINVAL;
	for (uint32_t i = 0; i < n; i++)
		for (uint32_t j = i + 1; j < n; j++)
			if (args->cwa_co_ids.cwa_co_ids_val[i] ==
			    args->cwa_co_ids.cwa_co_ids_val[j])
				return -EINVAL;
	if (!n) {
		*entry_count = 0;
		return 0;
	}
	staged = calloc(n, sizeof(*staged));
	if (!staged)
		return -ENOMEM;
	for (uint32_t i = 0; i < n; i++) {
		size_t offset = (size_t)i * args->cwa_chunk_size;
		chunk_owner4 owner = {
			.co_cohort_id = args->cwa_cohort_id,
			.co_client_id = args->cwa_client_id,
			.co_id = args->cwa_co_ids.cwa_co_ids_val[i],
		};

		len = args->cwa_chunks.cwa_chunks_len - offset;
		if (len > args->cwa_chunk_size)
			len = args->cwa_chunk_size;
		staged[i].algorithm = algorithm;
		ret = chunk_checksum_request_digest(
			algorithm, &args->cwa_guard, &owner,
			args->cwa_payload_id,
			(const uint8_t *)args->cwa_chunks.cwa_chunks_val +
				offset,
			len, staged[i].value, &staged[i].value_len);
		if (ret)
			goto out;
	}
	memcpy(entries, staged, n * sizeof(*staged));
	*entry_count = n;
out:
	free(staged);
	return ret;
}

int reffs_v4_checksum_plan_repair_request(
	const CHUNK_WRITE_REPAIR4args *args, uint32_t algorithm,
	struct reffs_v4_request_checksum *entries, size_t entry_capacity,
	size_t *entry_count)
{
	CHUNK_WRITE4args write;

	if (!args)
		return -EINVAL;
	write = (CHUNK_WRITE4args) {
		.cwa_offset = args->cwra_offset,
		.cwa_stable = args->cwra_stable,
		.cwa_cohort_id = args->cwra_cohort_id,
		.cwa_client_id = args->cwra_client_id,
		.cwa_co_ids = {
			.cwa_co_ids_len = args->cwra_co_ids.cwra_co_ids_len,
			.cwa_co_ids_val = args->cwra_co_ids.cwra_co_ids_val,
		},
		.cwa_payload_id = args->cwra_payload_id,
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = args->cwra_chunk_size,
		.cwa_checksums = {
			.cwa_checksums_len = args->cwra_checksums.cwra_checksums_len,
			.cwa_checksums_val = args->cwra_checksums.cwra_checksums_val,
		},
		.cwa_chunks = {
			.cwa_chunks_len = args->cwra_chunks.cwra_chunks_len,
			.cwa_chunks_val = args->cwra_chunks.cwra_chunks_val,
		},
	};
	return reffs_v4_checksum_plan_request(&write, algorithm, entries,
					      entry_capacity, entry_count);
}

static int validate_request(const struct request_view *v,
			    const chunk_guard4 *accepted_guards,
			    size_t guard_count, uint32_t stored_algorithm,
			    size_t entry_capacity, uint32_t *count)
{
	uint32_t n;
	int expected_len = chunk_checksum_expected_len(stored_algorithm);

	if (!v || !v->guard || expected_len < 0 || !v->client_id ||
	    v->client_id == UINT32_MAX ||
	    (v->guard->cwg_check != FALSE && v->guard->cwg_check != TRUE) ||
	    v->stable < UNSTABLE4 || v->stable > FILE_SYNC4 ||
	    (v->flags & ~CHUNK_WRITE_FLAGS_ACTIVATE_IF_EMPTY) ||
	    !v->chunk_size || v->chunk_size > CHUNK_MAX_PAYLOAD_BYTES ||
	    v->payload_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    (v->payload_len && !v->payload))
		return -EINVAL;
	n = v->payload_len / v->chunk_size +
	    (v->payload_len % v->chunk_size != 0);
	if (n > CHUNK_MAX_CHUNKS_PER_OP ||
	    (n && v->offset > UINT64_MAX - (uint64_t)(n - 1)) ||
	    (n && (!v->co_ids || !accepted_guards)) || v->co_ids_len != n ||
	    guard_count != n || entry_capacity < n ||
	    (v->checksums_len != 0 && v->checksums_len != n) ||
	    (v->checksums_len && !v->checksums))
		return -EINVAL;
	for (uint32_t i = 0; i < n; i++) {
		if (accepted_guards[i].cg_client_id != v->client_id)
			return -EINVAL;
		for (uint32_t j = i + 1; j < n; j++)
			if (v->co_ids[i] == v->co_ids[j])
				return -EINVAL;
		if (v->checksums_len) {
			const checksum4 *cs = &v->checksums[i];

			if (cs->cs_algorithm != stored_algorithm ||
			    cs->cs_value.cs_value_len !=
				    (uint32_t)expected_len ||
			    (expected_len && !cs->cs_value.cs_value_val))
				return -EINVAL;
		}
	}
	*count = n;
	return 0;
}

static int plan(const struct request_view *v,
		const chunk_guard4 *accepted_guards, size_t guard_count,
		uint32_t stored_algorithm,
		struct reffs_v4_checksum_entry *entries, size_t entry_capacity,
		size_t *entry_count, size_t *success_count)
{
	struct reffs_v4_checksum_entry *staged;
	size_t successes = 0;
	uint32_t n;
	int ret;

	if (!entry_count || !success_count)
		return -EINVAL;
	ret = validate_request(v, accepted_guards, guard_count,
			       stored_algorithm, entry_capacity, &n);
	if (ret)
		return ret;
	if (!n) {
		*entry_count = 0;
		*success_count = 0;
		return 0;
	}
	if (!entries)
		return -EINVAL;
	staged = calloc(n, sizeof(*staged));
	if (!staged)
		return -ENOMEM;
	for (uint32_t i = 0; i < n; i++) {
		struct reffs_v4_checksum_entry *e = &staged[i];
		size_t offset = (size_t)i * v->chunk_size;
		uint32_t len = v->payload_len - offset;

		if (len > v->chunk_size)
			len = v->chunk_size;
		e->owner = (chunk_owner4){
			.co_cohort_id = v->cohort_id,
			.co_client_id = v->client_id,
			.co_id = v->co_ids[i],
		};
		e->effective_len = len;
		if (v->checksums_len) {
			ret = chunk_checksum_request_verify(
				&v->checksums[i], v->guard, &e->owner,
				v->payload_id, v->payload + offset, len);
			if (ret == -EBADMSG) {
				e->status = NFS4ERR_IO;
				ret = 0;
				continue;
			}
			if (ret)
				goto out;
		}
		e->assigned_guard = accepted_guards[i];
		ret = chunk_checksum_generation_digest(
			stored_algorithm, &e->assigned_guard, &e->owner,
			v->payload_id, v->payload + offset, len,
			e->stored_checksum, &e->stored_checksum_len);
		if (ret)
			goto out;
		e->status = NFS4_OK;
		successes++;
	}
	memcpy(entries, staged, n * sizeof(*staged));
	*entry_count = n;
	*success_count = successes;
out:
	free(staged);
	return ret;
}

int reffs_v4_checksum_plan_write(const CHUNK_WRITE4args *args,
				 const chunk_guard4 *accepted_guards,
				 size_t guard_count, uint32_t stored_algorithm,
				 struct reffs_v4_checksum_entry *entries,
				 size_t entry_capacity, size_t *entry_count,
				 size_t *success_count)
{
	struct request_view v;

	if (!args)
		return -EINVAL;
	v = (struct request_view){
		.guard = &args->cwa_guard,
		.offset = args->cwa_offset,
		.stable = args->cwa_stable,
		.flags = args->cwa_flags,
		.cohort_id = args->cwa_cohort_id,
		.client_id = args->cwa_client_id,
		.co_ids = args->cwa_co_ids.cwa_co_ids_val,
		.co_ids_len = args->cwa_co_ids.cwa_co_ids_len,
		.payload_id = args->cwa_payload_id,
		.chunk_size = args->cwa_chunk_size,
		.checksums = args->cwa_checksums.cwa_checksums_val,
		.checksums_len = args->cwa_checksums.cwa_checksums_len,
		.payload = (const uint8_t *)args->cwa_chunks.cwa_chunks_val,
		.payload_len = args->cwa_chunks.cwa_chunks_len,
	};
	return plan(&v, accepted_guards, guard_count, stored_algorithm, entries,
		    entry_capacity, entry_count, success_count);
}

int reffs_v4_checksum_plan_repair(const CHUNK_WRITE_REPAIR4args *args,
				  const chunk_guard4 *accepted_guards,
				  size_t guard_count, uint32_t stored_algorithm,
				  struct reffs_v4_checksum_entry *entries,
				  size_t entry_capacity, size_t *entry_count,
				  size_t *success_count)
{
	write_chunk_guard4 unchecked = { .cwg_check = FALSE };
	struct request_view v;

	if (!args)
		return -EINVAL;
	v = (struct request_view){
		.guard = &unchecked,
		.offset = args->cwra_offset,
		.stable = args->cwra_stable,
		.cohort_id = args->cwra_cohort_id,
		.client_id = args->cwra_client_id,
		.co_ids = args->cwra_co_ids.cwra_co_ids_val,
		.co_ids_len = args->cwra_co_ids.cwra_co_ids_len,
		.payload_id = args->cwra_payload_id,
		.chunk_size = args->cwra_chunk_size,
		.checksums = args->cwra_checksums.cwra_checksums_val,
		.checksums_len = args->cwra_checksums.cwra_checksums_len,
		.payload = (const uint8_t *)args->cwra_chunks.cwra_chunks_val,
		.payload_len = args->cwra_chunks.cwra_chunks_len,
	};
	return plan(&v, accepted_guards, guard_count, stored_algorithm, entries,
		    entry_capacity, entry_count, success_count);
}

int reffs_v4_checksum_write_request_check(
	const CHUNK_WRITE4args *args, uint32_t algorithm,
	struct reffs_v4_write_request_check *checked)
{
	struct reffs_v4_write_request_check staged;
	uint32_t count;
	int expected_len;

	expected_len = chunk_checksum_expected_len(algorithm);
	if (!args || !checked || expected_len < 0 || !args->cwa_client_id ||
	    args->cwa_client_id == UINT32_MAX ||
	    (args->cwa_guard.cwg_check != FALSE &&
	     args->cwa_guard.cwg_check != TRUE) ||
	    args->cwa_stable < UNSTABLE4 || args->cwa_stable > FILE_SYNC4 ||
	    (args->cwa_flags & ~CHUNK_WRITE_FLAGS_ACTIVATE_IF_EMPTY) ||
	    !args->cwa_chunk_size ||
	    args->cwa_chunk_size > CHUNK_MAX_PAYLOAD_BYTES ||
	    args->cwa_chunks.cwa_chunks_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    (args->cwa_chunks.cwa_chunks_len &&
	     !args->cwa_chunks.cwa_chunks_val))
		return -EINVAL;
	count = args->cwa_chunks.cwa_chunks_len / args->cwa_chunk_size +
		(args->cwa_chunks.cwa_chunks_len % args->cwa_chunk_size != 0);
	if (count > CHUNK_MAX_CHUNKS_PER_OP ||
	    (count && args->cwa_offset > UINT64_MAX - (uint64_t)(count - 1)) ||
	    args->cwa_co_ids.cwa_co_ids_len != count ||
	    (count && !args->cwa_co_ids.cwa_co_ids_val) ||
	    (args->cwa_checksums.cwa_checksums_len != 0 &&
	     args->cwa_checksums.cwa_checksums_len != count) ||
	    (args->cwa_checksums.cwa_checksums_len &&
	     !args->cwa_checksums.cwa_checksums_val))
		return -EINVAL;
	for (uint32_t i = 0; i < count; i++) {
		for (uint32_t j = i + 1; j < count; j++)
			if (args->cwa_co_ids.cwa_co_ids_val[i] ==
			    args->cwa_co_ids.cwa_co_ids_val[j])
				return -EINVAL;
		if (args->cwa_checksums.cwa_checksums_len) {
			const checksum4 *cs =
				&args->cwa_checksums.cwa_checksums_val[i];

			if (cs->cs_algorithm != algorithm ||
			    cs->cs_value.cs_value_len !=
				    (uint32_t)expected_len ||
			    (expected_len && !cs->cs_value.cs_value_val))
				return -EINVAL;
		}
	}
	staged = (struct reffs_v4_write_request_check){
		.args = args,
		.count = count,
		.algorithm = algorithm,
	};
	*checked = staged;
	return 0;
}

int reffs_v4_checksum_write_generation_match_checked(
	const struct reffs_v4_write_request_check *checked, uint32_t position,
	const chunk_guard4 *assigned_guard,
	const struct reffs_v4_retained_generation *joined)
{
	const CHUNK_WRITE4args *args;
	checksum4 stored_checksum;
	chunk_owner4 owner;
	size_t offset;
	uint32_t length;
	int ret;

	if (!checked || !checked->args || !assigned_guard || !joined ||
	    position >= checked->count ||
	    joined->algorithm != checked->algorithm ||
	    joined->checksum_len !=
		    (uint32_t)chunk_checksum_expected_len(checked->algorithm) ||
	    !joined->payload || !joined->payload_len ||
	    joined->payload_len > CHUNK_MAX_PAYLOAD_BYTES)
		return -EINVAL;
	args = checked->args;
	offset = (size_t)position * args->cwa_chunk_size;
	length = args->cwa_chunks.cwa_chunks_len - offset;
	if (length > args->cwa_chunk_size)
		length = args->cwa_chunk_size;
	owner = (chunk_owner4){
		.co_cohort_id = args->cwa_cohort_id,
		.co_client_id = args->cwa_client_id,
		.co_id = args->cwa_co_ids.cwa_co_ids_val[position],
	};
	if (args->cwa_checksums.cwa_checksums_len) {
		ret = chunk_checksum_request_verify(
			&args->cwa_checksums.cwa_checksums_val[position],
			&args->cwa_guard, &owner, args->cwa_payload_id,
			(const uint8_t *)args->cwa_chunks.cwa_chunks_val +
				offset,
			length);
		if (ret)
			return ret;
	}
	if (joined->index != args->cwa_offset + position ||
	    joined->guard_gen != assigned_guard->cg_gen_id ||
	    joined->guard_client != assigned_guard->cg_client_id ||
	    joined->owner_cohort != owner.co_cohort_id ||
	    joined->owner_client != owner.co_client_id ||
	    joined->owner_id != owner.co_id ||
	    joined->payload_id != args->cwa_payload_id ||
	    joined->payload_len != length ||
	    memcmp(joined->payload,
		   (const uint8_t *)args->cwa_chunks.cwa_chunks_val + offset,
		   length))
		return -EBADMSG;
	stored_checksum = (checksum4) {
		.cs_algorithm = joined->algorithm,
		.cs_value = {
			.cs_value_len = joined->checksum_len,
			.cs_value_val = (char *)joined->checksum,
		},
	};
	return chunk_checksum_generation_verify(
		&stored_checksum, assigned_guard, &owner, joined->payload_id,
		joined->payload, joined->payload_len);
}

int reffs_v4_checksum_write_generation_match(
	const CHUNK_WRITE4args *args, uint32_t position,
	const chunk_guard4 *assigned_guard,
	const struct reffs_v4_retained_generation *joined)
{
	struct reffs_v4_write_request_check checked;
	int ret;

	if (!joined || !assigned_guard)
		return -EINVAL;
	ret = reffs_v4_checksum_write_request_check(args, joined->algorithm,
						    &checked);
	if (ret)
		return ret;
	return reffs_v4_checksum_write_generation_match_checked(
		&checked, position, assigned_guard, joined);
}

void reffs_v4_checksum_plan_write_wire_free(CHUNK_WRITE4res *result)
{
	CHUNK_WRITE4resok *ok;

	if (!result)
		return;
	if (result->cwr_status == NFS4_OK) {
		ok = &result->CHUNK_WRITE4res_u.cwr_resok4;
		free(ok->cwr_block_status.cwr_block_status_val);
		free(ok->cwr_block_activated.cwr_block_activated_val);
		free(ok->cwr_owners.cwr_owners_val);
	}
	memset(result, 0, sizeof(*result));
}

int reffs_v4_checksum_plan_write_wire_budget(size_t count,
					     uint64_t response_budget)
{
	if (count > CHUNK_MAX_CHUNKS_PER_OP)
		return -EINVAL;
	if (response_budget < 4)
		return -ENOSPC;
	/* status, stability, verifier, count, three lengths, then three
	 * co-indexed fixed-width elements per requested chunk. */
	return 32 + count * 24 > response_budget ? -EMSGSIZE : 0;
}

int reffs_v4_checksum_plan_write_wire(
	const struct reffs_v4_write_result_entry *entries, size_t count,
	stable_how4 requested, stable_how4 committed,
	const uint8_t verifier[NFS4_VERIFIER_SIZE], uint64_t response_budget,
	CHUNK_WRITE4res *result)
{
	CHUNK_WRITE4res staged = { .cwr_status = NFS4_OK };
	CHUNK_WRITE4resok *ok = &staged.CHUNK_WRITE4res_u.cwr_resok4;
	uint32_t successes = 0;
	u_long size;
	int ret = -EINVAL;

	if (!result || !verifier || count > CHUNK_MAX_CHUNKS_PER_OP ||
	    (count && !entries) || requested < UNSTABLE4 ||
	    requested > FILE_SYNC4 || committed < requested ||
	    committed > FILE_SYNC4)
		return -EINVAL;
	ret = reffs_v4_checksum_plan_write_wire_budget(count, response_budget);
	if (ret)
		return ret;
	for (size_t i = 0; i < count; i++) {
		/* Requested UNSTABLE4 never permits the activation shortcut,
		 * even if the store later reports a stronger committed level. */
		if (!entries[i].owner.co_client_id ||
		    entries[i].owner.co_client_id == UINT32_MAX ||
		    (entries[i].activated &&
		     (entries[i].status != NFS4_OK || requested == UNSTABLE4)))
			return -EINVAL;
		if (entries[i].status == NFS4_OK)
			successes++;
	}
	ok->cwr_count = successes;
	ok->cwr_committed = committed;
	memcpy(ok->cwr_writeverf, verifier, sizeof(ok->cwr_writeverf));
	ok->cwr_block_status.cwr_block_status_len = count;
	ok->cwr_block_activated.cwr_block_activated_len = count;
	ok->cwr_owners.cwr_owners_len = count;
	if (count) {
		ok->cwr_block_status.cwr_block_status_val = calloc(
			count,
			sizeof(*ok->cwr_block_status.cwr_block_status_val));
		ok->cwr_block_activated.cwr_block_activated_val = calloc(
			count, sizeof(*ok->cwr_block_activated
					       .cwr_block_activated_val));
		ok->cwr_owners.cwr_owners_val =
			calloc(count, sizeof(*ok->cwr_owners.cwr_owners_val));
		if (!ok->cwr_block_status.cwr_block_status_val ||
		    !ok->cwr_block_activated.cwr_block_activated_val ||
		    !ok->cwr_owners.cwr_owners_val) {
			ret = -ENOMEM;
			goto out;
		}
	}
	for (size_t i = 0; i < count; i++) {
		ok->cwr_block_status.cwr_block_status_val[i] =
			entries[i].status;
		ok->cwr_block_activated.cwr_block_activated_val[i] =
			entries[i].activated;
		ok->cwr_owners.cwr_owners_val[i] = entries[i].owner;
	}
	size = xdr_sizeof((xdrproc_t)xdr_CHUNK_WRITE4res, &staged);
	if (size != 32 + count * 24) {
		ret = -EBADMSG;
		goto out;
	}
	*result = staged;
	return 0;
out:
	reffs_v4_checksum_plan_write_wire_free(&staged);
	return ret;
}

int reffs_v4_checksum_plan_read_generation(
	const struct reffs_v4_retained_generation *joined,
	const chunk_guard4 *current_guard, uint32_t layout_algorithm,
	struct reffs_v4_read_entry_plan *result)
{
	struct reffs_v4_read_entry_plan staged = { 0 };
	chunk_guard4 stored_guard;
	checksum4 stored_checksum;
	int ret;

	if (!joined || !current_guard || !result || !joined->payload ||
	    !joined->payload_len ||
	    joined->payload_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    joined->algorithm != layout_algorithm ||
	    chunk_checksum_expected_len(layout_algorithm) < 0 ||
	    joined->checksum_len !=
		    (uint32_t)chunk_checksum_expected_len(layout_algorithm))
		return -EINVAL;
	stored_guard = (chunk_guard4){
		.cg_gen_id = joined->guard_gen,
		.cg_client_id = joined->guard_client,
	};
	staged.owner = (chunk_owner4){
		.co_cohort_id = joined->owner_cohort,
		.co_client_id = joined->owner_client,
		.co_id = joined->owner_id,
	};
	stored_checksum = (checksum4) {
		.cs_algorithm = joined->algorithm,
		.cs_value = {
			.cs_value_len = joined->checksum_len,
			.cs_value_val = (char *)joined->checksum,
		},
	};
	ret = chunk_checksum_generation_verify(
		&stored_checksum, &stored_guard, &staged.owner,
		joined->payload_id, joined->payload, joined->payload_len);
	if (ret)
		return ret;
	staged.status = NFS4_OK;
	staged.current_guard = *current_guard;
	staged.payload_id = joined->payload_id;
	staged.payload = joined->payload;
	staged.effective_len = joined->payload_len;
	ret = chunk_checksum_generation_digest(
		layout_algorithm, current_guard, &staged.owner,
		staged.payload_id, staged.payload, staged.effective_len,
		staged.response_checksum, &staged.response_checksum_len);
	if (!ret)
		*result = staged;
	return ret;
}

int reffs_v4_checksum_plan_read_hole(uint32_t nominal_len,
				     uint32_t layout_algorithm,
				     uint8_t *payload, size_t payload_capacity,
				     struct reffs_v4_read_entry_plan *result)
{
	struct reffs_v4_read_entry_plan staged = { 0 };
	uint8_t *zeros;
	int ret;

	if (!result || !payload || !nominal_len ||
	    chunk_checksum_expected_len(layout_algorithm) < 0)
		return -EINVAL;
	if (nominal_len > CHUNK_MAX_PAYLOAD_BYTES)
		return -EMSGSIZE;
	if (payload_capacity < nominal_len)
		return -ENOSPC;
	zeros = calloc(nominal_len, 1);
	if (!zeros)
		return -ENOMEM;
	ret = chunk_checksum_generation_digest(
		layout_algorithm, &staged.current_guard, &staged.owner, 0,
		zeros, nominal_len, staged.response_checksum,
		&staged.response_checksum_len);
	if (!ret) {
		memset(payload, 0, nominal_len);
		staged.status = NFS4ERR_NOENT;
		staged.payload = payload;
		staged.effective_len = nominal_len;
		*result = staged;
	}
	free(zeros);
	return ret;
}

int reffs_v4_checksum_plan_read_prefix(
	const struct reffs_v4_read_entry_plan *entries, size_t available_count,
	uint64_t offset, uint32_t requested_count, uint64_t high_water,
	uint32_t layout_algorithm, uint64_t empty_response_bytes,
	uint64_t response_limit, struct reffs_v4_read_prefix_plan *result)
{
	struct reffs_v4_read_prefix_plan staged = {
		.status = NFS4_OK,
		.encoded_bytes = empty_response_bytes,
	};
	uint64_t remaining = offset < high_water ? high_water - offset : 0;
	int checksum_len = chunk_checksum_expected_len(layout_algorithm);

	if (!result || checksum_len < 0 ||
	    high_water > REFFS_V4_RETAINED_MAX_ROWS ||
	    requested_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    available_count > requested_count || available_count > remaining ||
	    (available_count && !entries))
		return -EINVAL;
	if (empty_response_bytes > response_limit) {
		staged.status = NFS4ERR_REP_TOO_BIG;
		staged.encoded_bytes = 0;
		*result = staged;
		return 0;
	}
	for (size_t i = 0; i < available_count; i++) {
		const struct reffs_v4_read_entry_plan *entry = &entries[i];
		uint64_t entry_bytes;

		if ((entry->status != NFS4_OK &&
		     entry->status != NFS4ERR_NOENT) ||
		    !entry->payload || !entry->effective_len ||
		    entry->effective_len > CHUNK_MAX_PAYLOAD_BYTES ||
		    entry->response_checksum_len != (uint32_t)checksum_len)
			return -EINVAL;
		/* read_chunk4 has 52 fixed XDR bytes, including the two opaque
		 * length words; the values and payload are separately padded. */
		entry_bytes =
			52 + (((uint64_t)checksum_len + 3) & ~UINT64_C(3)) +
			(((uint64_t)entry->effective_len + 3) & ~UINT64_C(3));
		if (entry->effective_len >
			    CHUNK_MAX_PAYLOAD_BYTES - staged.payload_bytes ||
		    entry_bytes > response_limit - staged.encoded_bytes) {
			if (!staged.count) {
				staged.status = NFS4ERR_REP_TOO_BIG;
				staged.encoded_bytes = 0;
			}
			break;
		}
		staged.payload_bytes += entry->effective_len;
		staged.encoded_bytes += entry_bytes;
		staged.count++;
	}
	staged.eof = offset >= high_water ||
		     (staged.count && staged.count == remaining);
	*result = staged;
	return 0;
}

void reffs_v4_checksum_plan_read_wire_free(CHUNK_READ4res *result)
{
	if (!result)
		return;
	if (result->crr_status == NFS4_OK) {
		CHUNK_READ4resok *ok = &result->CHUNK_READ4res_u.crr_resok4;

		for (uint32_t i = 0; i < ok->crr_chunks.crr_chunks_len; i++) {
			free(ok->crr_chunks.crr_chunks_val[i]
				     .cr_checksum.cs_value.cs_value_val);
			free(ok->crr_chunks.crr_chunks_val[i]
				     .cr_chunk.cr_chunk_val);
		}
		free(ok->crr_chunks.crr_chunks_val);
	}
	memset(result, 0, sizeof(*result));
}

int reffs_v4_checksum_plan_read_wire(
	const struct reffs_v4_read_prefix_plan *prefix,
	const struct reffs_v4_read_entry_plan *entries,
	uint32_t layout_algorithm, uint64_t empty_response_bytes,
	CHUNK_READ4res *result)
{
	CHUNK_READ4res staged = { 0 };
	uint64_t payload_bytes = 0, response_bytes = empty_response_bytes;
	int checksum_len = chunk_checksum_expected_len(layout_algorithm);
	int ret = -EINVAL;

	if (!prefix || !result || checksum_len < 0 ||
	    empty_response_bytes < 12 ||
	    prefix->count > CHUNK_MAX_CHUNKS_PER_OP ||
	    (prefix->count && !entries))
		return -EINVAL;
	if (prefix->status == NFS4ERR_REP_TOO_BIG) {
		if (prefix->count || prefix->eof || prefix->payload_bytes ||
		    prefix->encoded_bytes)
			return -EINVAL;
		staged.crr_status = NFS4ERR_REP_TOO_BIG;
		if (xdr_sizeof((xdrproc_t)xdr_CHUNK_READ4res, &staged) != 4)
			return -EBADMSG;
		*result = staged;
		return 0;
	}
	if (prefix->status != NFS4_OK ||
	    prefix->encoded_bytes < empty_response_bytes)
		return -EINVAL;
	staged.crr_status = NFS4_OK;
	CHUNK_READ4resok *ok = &staged.CHUNK_READ4res_u.crr_resok4;

	ok->crr_eof = prefix->eof;
	ok->crr_chunks.crr_chunks_len = prefix->count;
	if (prefix->count) {
		ok->crr_chunks.crr_chunks_val =
			calloc(prefix->count, sizeof(read_chunk4));
		if (!ok->crr_chunks.crr_chunks_val)
			return -ENOMEM;
	}
	for (uint32_t i = 0; i < prefix->count; i++) {
		const struct reffs_v4_read_entry_plan *entry = &entries[i];
		read_chunk4 *wire = &ok->crr_chunks.crr_chunks_val[i];
		u_long width;

		if ((entry->status != NFS4_OK &&
		     entry->status != NFS4ERR_NOENT) ||
		    !entry->payload || !entry->effective_len ||
		    entry->effective_len >
			    CHUNK_MAX_PAYLOAD_BYTES - payload_bytes ||
		    entry->response_checksum_len != (uint32_t)checksum_len)
			goto out;
		if (entry->status == NFS4ERR_NOENT &&
		    (entry->owner.co_cohort_id || entry->owner.co_client_id ||
		     entry->owner.co_id || entry->current_guard.cg_gen_id ||
		     entry->current_guard.cg_client_id || entry->payload_id))
			goto out;
		if (entry->status == NFS4ERR_NOENT)
			for (uint32_t byte = 0; byte < entry->effective_len;
			     byte++)
				if (entry->payload[byte])
					goto out;
		wire->cr_checksum.cs_algorithm = layout_algorithm;
		wire->cr_checksum.cs_value.cs_value_len = checksum_len;
		if (checksum_len) {
			wire->cr_checksum.cs_value.cs_value_val =
				malloc(checksum_len);
			if (!wire->cr_checksum.cs_value.cs_value_val) {
				ret = -ENOMEM;
				goto out;
			}
			memcpy(wire->cr_checksum.cs_value.cs_value_val,
			       entry->response_checksum, checksum_len);
		}
		wire->cr_chunk.cr_chunk_val = malloc(entry->effective_len);
		if (!wire->cr_chunk.cr_chunk_val) {
			ret = -ENOMEM;
			goto out;
		}
		memcpy(wire->cr_chunk.cr_chunk_val, entry->payload,
		       entry->effective_len);
		wire->cr_chunk.cr_chunk_len = entry->effective_len;
		wire->cr_effective_len = entry->effective_len;
		wire->cr_owner = entry->owner;
		wire->cr_guard = entry->current_guard;
		wire->cr_payload_id = entry->payload_id;
		wire->cr_status = entry->status;
		if (chunk_checksum_generation_verify(
			    &wire->cr_checksum, &wire->cr_guard,
			    &wire->cr_owner, wire->cr_payload_id,
			    (const uint8_t *)wire->cr_chunk.cr_chunk_val,
			    wire->cr_effective_len)) {
			ret = -EBADMSG;
			goto out;
		}
		width = xdr_sizeof((xdrproc_t)xdr_read_chunk4, wire);
		if (!width || width > UINT64_MAX - response_bytes) {
			ret = -EBADMSG;
			goto out;
		}
		response_bytes += width;
		payload_bytes += entry->effective_len;
	}
	if (prefix->payload_bytes != payload_bytes ||
	    prefix->encoded_bytes != response_bytes ||
	    xdr_sizeof((xdrproc_t)xdr_CHUNK_READ4res, &staged) !=
		    (response_bytes - empty_response_bytes) + 12) {
		ret = -EBADMSG;
		goto out;
	}
	*result = staged;
	return 0;
out:
	reffs_v4_checksum_plan_read_wire_free(&staged);
	return ret;
}
