/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef EC_PIPELINE_INTERNAL_H
#define EC_PIPELINE_INTERNAL_H

/*
 * Whitebox surface for ec_pipeline.c.  Tests include this header
 * to drive the per-mirror CHUNK dispatch (ec_chunk_write /
 * ec_chunk_read) directly without standing up a full LAYOUTGET +
 * encoding stack.  The short-circuit dispatch hook lives at
 * the very top of those functions; the partial-2-mirrors test
 * needs to exercise the hook with synthetic per-mirror em_local
 * flags, so the test allocates a struct ec_context on the stack
 * and calls the helper directly.
 *
 * Same precedent as ps_write_buffer_internal.h: the consumer is
 * in the same library, the helper is one-call-deep, and stacking
 * up accessors would be more code than just exposing the struct.
 * Production callers outside ec_pipeline.c do NOT include this
 * header.
 */

#include <stdint.h>
#include <stddef.h>

#include "nfsv42_xdr.h"
#include "ec_client.h"
#include "ps_state.h"

/*
 * Mirror of the static struct ec_context in ec_pipeline.c.  Kept
 * in sync with ec_pipeline.c -- if a field is added to its
 * private definition without updating this header, compilation will
 * not catch the divergence because the two translation units declare
 * independent types.
 *
 * The compiler does NOT verify struct identity across TUs -- C
 * does not have nominal struct typing.  ec_pipeline.c's local
 * `struct ec_context` and this declaration are independent type
 * declarations that happen to share a name; the linker resolves
 * pointer-to-struct references by name + binary layout.  Field
 * order / alignment must match exactly.
 */
/* Mirror of EC_CTX_MAX_MIRRORS in ec_pipeline.c -- field-layout
 * lock-step. */
#define EC_CTX_MAX_MIRRORS 16

struct ec_context {
	struct mds_session *ctx_ms;
	struct mds_file ctx_file;
	struct ec_layout ctx_layout;
	struct ec_device *ctx_devs;
	struct ds_conn *ctx_conns; /* NFSv3 DS connections (v1) */
	/*
	 * NFSv4.2 DS sessions, one pointer per mirror.  Pointer (not
	 * inline struct) so that combined-mode dedup -- multiple
	 * mirrors resolving to the same DS host:port -- can SHARE a
	 * single mds_session via pointer copy instead of struct copy.
	 * The earlier struct-copy form gave each "mirror" its own
	 * slot_seqid counter on the same NFSv4.1 sessionid, which
	 * aliased into the server's DRC and silently no-op'd writes /
	 * reads for all but the first mirror.  Each unique connection
	 * is heap-allocated; duplicates share the pointer and are
	 * destroyed exactly once by ec_disconnect_all.
	 */
	struct mds_session **ctx_ds_sess;
	struct ec_encoding *ctx_encoding;
	uint32_t ctx_k;
	uint32_t ctx_m;
	uint64_t ctx_cohort_id;
	struct ps_listener_state *ctx_pls;
	bool ctx_plain_read;
	bool ctx_replicated_read;
	/*
	 * cwa_guard CAS plumbing; this must match ec_pipeline.c's
	 * matching declaration.  Tests don't drive
	 * this surface today (the dispatch test passes NULL guards),
	 * but the layout must match exactly because pointer-to-struct
	 * references across this whitebox/internal boundary are
	 * resolved by binary layout, not C nominal typing.
	 */
	chunk_owner4 ctx_read_owners[EC_CTX_MAX_MIRRORS];
	/*
	 * The per-chunk CAS state that came back with those owners.
	 * Separate array because the guard is a separate wire field --
	 * the owner names the writer and its transaction, the guard is
	 * the data server's generation counter.  This is what a
	 * subsequent cwa_guard must present.
	 */
	chunk_guard4 ctx_read_guards[EC_CTX_MAX_MIRRORS];
	bool ctx_read_owners_valid;
};

/* The admission check precedes allocation and any DS connection. */
int ec_resolve_mirrors(struct ec_context *ctx);

/* Prepared-context transaction core for the PS guarded RMW wrapper and
 * focused synthetic controls. It does not own or close ctx or scratch. */
int ec_rmw_stripe_with_context(struct ec_context *ctx,
			       struct mds_session *ms, struct mds_file *mf,
			       uint64_t stripe_no, uint8_t *scratch,
			       size_t stripe_len, int k, int m,
			       enum ec_encoding_type encoding_type,
			       layouttype4 layout_type, size_t shard_size,
			       const struct authunix_parms *creds,
			       struct ps_listener_state *pls,
			       ec_stripe_overlay_fn overlay, void *overlay_arg,
			       uint8_t mds_verf_out[8], bool *mds_verf_set_out,
			       unsigned int *read_attempts,
			       unsigned int *read_failures, bool *write_attempted);

/* One FFv2 PASSTHROUGH stable-write pass over every selected mirror.
 * Tests supply resolved sessions without opening network connections. */
int ec_v2_plain_write_mirrors(struct ec_context *ctx, const uint8_t *data,
			      size_t data_len, uint32_t *failed_mirror);
int ec_v2_plain_write_reported(struct ec_context *ctx, const uint8_t *data,
			       size_t data_len);
int ec_v2_plain_read_mirrors(struct ec_context *ctx, uint8_t *buf,
			     size_t buf_len, size_t *out_len);

/* Checked stripe count and optional padded byte length. */
int ec_stripe_round_up(size_t length, size_t stripe_size,
		       size_t *stripe_count, size_t *padded_length);

/* Exact CHUNK read reply capacity and wire block count, with no overflow. */
int ec_checked_chunk_read_size(size_t shard_bytes, uint32_t chunk_size,
			       size_t *allocated_bytes, uint32_t *block_count);

/* A uint64_t loss mask cannot select shard positions above 63. */
bool ec_shard_mask_has(uint64_t mask, size_t index);

/* Checked v2 block stride and FINALIZE/COMMIT range count. */
int ec_checked_block_plan(size_t stripe_count, size_t ds_stride,
			  uint32_t chunk_size, uint32_t *blocks_per_stripe,
			  uint32_t *total_blocks);

/* Checked v2 stripe base and its uint32_t owner ID. */
int ec_checked_block_base(uint64_t stripe_no, size_t ds_stride,
			  uint32_t chunk_size, uint32_t *blocks_per_stripe,
			  uint64_t *base_block, uint32_t *owner_id);

/* Checked v2 read block offset and local byte conversion. */
int ec_checked_read_block_offset(uint64_t stripe_no, size_t ds_stride,
				 uint32_t chunk_size, uint64_t *block_offset);

/* Byte overlap for a validated stripe and request range. */
void ec_range_stripe_overlap(uint64_t stripe_no, size_t stripe_data,
			  uint64_t offset, size_t length,
			  size_t *sub_off_in_stripe,
			  size_t *sub_off_in_data, size_t *sub_len);

/* Validate the file-info stateid for the selected v2 coupling tuple. */
bool ec_v2_data_stateid_matches_coupling(const stateid4 *stateid,
					 bool trusted_stateid);

/*
 * Per-mirror CHUNK_WRITE.  Short-circuit dispatch lives
 * at the top of this function (em_local && ctx_pls &&
 * pls_sc_write_fn).  Returns 0 on success, -errno on failure.
 * The dispatch path through pls_sc_write_fn returns whatever the
 * installed stub returns; the RPC path returns the ds_chunk_write
 * status (which falls through to mds_compound_send_with_auth).
 *
 * Public via this internal header for
 * ec_pipeline_dispatch_test.c.  ec_pipeline.c retains its single
 * definition; the test TU links against it through the
 * libreffs_nfs4_ps.la static archive.
 */
int ec_chunk_write(struct ec_context *ctx, int mirror_idx,
		   uint64_t block_offset, uint32_t chunk_sz, const uint8_t *src,
		   uint32_t wsz, uint64_t cohort_id, uint32_t owner_id,
		   const chunk_guard4 *guard);

int ec_chunk_write_observed(struct ec_context *ctx, int mirror_idx,
			    uint64_t block_offset, uint32_t chunk_sz,
			    const uint8_t *src, uint32_t wsz,
			    uint64_t cohort_id, uint32_t owner_id,
			    const chunk_guard4 *guard,
			    struct ps_chunk_write_observation *observation);

/* Internal whole-file pre-COMMIT discharge, exposed to the mock fixture. */
int ec_rollback_whole_file_known(struct ec_context *ctx,
				 size_t completed_stripes,
				 unsigned int successful_shards,
				 int failed_mirror,
				 uint32_t blocks_per_stripe,
				 uint32_t chunk_sz, size_t shard_size,
				 struct ps_chunk_write_observation *observation);

/* Retry eligibility before any accepted shard in this write attempt. */
bool ec_write_stripe_retry_safe(size_t earlier_stripes,
				unsigned int successful_shards);

/*
 * Per-mirror CHUNK_READ.  Mirrors ec_chunk_write -- same
 * dispatch hook at the top, same fall-through to ds_chunk_read
 * on the RPC path.  out_owners and out_guards (both optional,
 * NULL = skip) capture each returned block's chunk_owner4 and
 * chunk_guard4.  The guard is what a later CHUNK_WRITE presents
 * as cwa_guard: the generation lives there, not in the owner.
 */
int ec_chunk_read(struct ec_context *ctx, int mirror_idx, uint64_t block_offset,
		  uint32_t nblk, uint8_t *shard, uint32_t rd_chunk_sz,
		  uint32_t expected_bytes,
		  uint32_t *nread, chunk_owner4 *out_owners,
		  chunk_guard4 *out_guards);

/* Select a repair write's data authorization, or refuse an unsupported pair. */
int ec_repair_data_stateid(const struct ec_context *ctx, int mirror_idx,
			   const stateid4 **out);

/* The EC CHUNK path refuses FFv2 PASSTHROUGH before DS dispatch. */
int ec_layout_validate_request(const struct ec_layout *layout, int k, int m,
			       enum ec_encoding_type encoding_type);

#endif /* EC_PIPELINE_INTERNAL_H */
