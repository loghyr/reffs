/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "nfs4/chunk_checksum.h"
#include "chunk_v4_request.h"

struct request_view {
	const write_chunk_guard4 *guard;
	uint64_t cohort_id;
	uint32_t client_id;
	const uint32_t *co_ids;
	uint32_t co_ids_len;
	uint32_t payload_id;
	uint32_t chunk_size;
	const uint8_t *payload;
	uint32_t payload_len;
};

static int plan(const struct request_view *v, uint32_t algorithm,
	struct ps_v4_request_checksum *entries, size_t capacity,
	size_t *entry_count)
{
	struct ps_v4_request_checksum *staged;
	uint32_t count;
	int ret;

	if (!v || !entry_count || !v->guard ||
	    (v->guard->cwg_check != FALSE && v->guard->cwg_check != TRUE) ||
	    !v->client_id || v->client_id == UINT32_MAX ||
	    chunk_checksum_expected_len(algorithm) < 0 ||
	    !v->chunk_size || v->chunk_size > CHUNK_MAX_PAYLOAD_BYTES ||
	    v->payload_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    (v->payload_len && !v->payload))
		return -EINVAL;
	count = v->payload_len / v->chunk_size +
		(v->payload_len % v->chunk_size != 0);
	if (count > CHUNK_MAX_CHUNKS_PER_OP || v->co_ids_len != count ||
	    capacity < count || (count && (!entries || !v->co_ids)))
		return -EINVAL;
	for (uint32_t i = 0; i < count; i++)
		for (uint32_t j = i + 1; j < count; j++)
			if (v->co_ids[i] == v->co_ids[j])
				return -EINVAL;
	if (!count) {
		*entry_count = 0;
		return 0;
	}
	staged = calloc(count, sizeof(*staged));
	if (!staged)
		return -ENOMEM;
	for (uint32_t i = 0; i < count; i++) {
		chunk_owner4 owner = {
			.co_cohort_id = v->cohort_id,
			.co_client_id = v->client_id,
			.co_id = v->co_ids[i],
		};
		size_t offset = (size_t)i * v->chunk_size;
		uint32_t len = v->payload_len - offset;

		if (len > v->chunk_size)
			len = v->chunk_size;
		ret = chunk_checksum_request_digest(algorithm, v->guard,
			&owner, v->payload_id, v->payload + offset, len,
			staged[i].value, &staged[i].value_len);
		if (ret)
			goto out;
	}
	memcpy(entries, staged, count * sizeof(*staged));
	*entry_count = count;
out:
	free(staged);
	return ret;
}

int ps_v4_request_checksums_write(const CHUNK_WRITE4args *args,
	uint32_t algorithm, struct ps_v4_request_checksum *entries,
	size_t capacity, size_t *entry_count)
{
	struct request_view v;

	if (!args)
		return -EINVAL;
	v = (struct request_view) {
		.guard = &args->cwa_guard,
		.cohort_id = args->cwa_cohort_id,
		.client_id = args->cwa_client_id,
		.co_ids = args->cwa_co_ids.cwa_co_ids_val,
		.co_ids_len = args->cwa_co_ids.cwa_co_ids_len,
		.payload_id = args->cwa_payload_id,
		.chunk_size = args->cwa_chunk_size,
		.payload = (const uint8_t *)args->cwa_chunks.cwa_chunks_val,
		.payload_len = args->cwa_chunks.cwa_chunks_len,
	};
	return plan(&v, algorithm, entries, capacity, entry_count);
}

int ps_v4_request_checksums_repair(const CHUNK_WRITE_REPAIR4args *args,
	uint32_t algorithm, struct ps_v4_request_checksum *entries,
	size_t capacity, size_t *entry_count)
{
	write_chunk_guard4 unchecked = { .cwg_check = FALSE };
	struct request_view v;

	if (!args)
		return -EINVAL;
	v = (struct request_view) {
		.guard = &unchecked,
		.cohort_id = args->cwra_cohort_id,
		.client_id = args->cwra_client_id,
		.co_ids = args->cwra_co_ids.cwra_co_ids_val,
		.co_ids_len = args->cwra_co_ids.cwra_co_ids_len,
		.payload_id = args->cwra_payload_id,
		.chunk_size = args->cwra_chunk_size,
		.payload = (const uint8_t *)args->cwra_chunks.cwra_chunks_val,
		.payload_len = args->cwra_chunks.cwra_chunks_len,
	};
	return plan(&v, algorithm, entries, capacity, entry_count);
}
