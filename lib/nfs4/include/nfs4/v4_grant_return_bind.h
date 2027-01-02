/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_GRANT_RETURN_BIND_H
#define _NFS4_V4_GRANT_RETURN_BIND_H

#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_issued_layout.h"
#include "nfs4/v4_ioerr_batch.h"
#include "nfs4/v4_ioerr_receipt.h"

#define REFFS_V4_TRUSTED_GRANT_MAX_ENTRIES 32U
#define REFFS_V4_TRUSTED_GRANT_MAX_FH 128U
#define REFFS_V4_TRUSTED_OTHER_LEN 12U

struct reffs_v4_trusted_token_cursor {
	uint8_t issuer_id[16];
	uint8_t next_other[REFFS_V4_TRUSTED_OTHER_LEN];
};

/* Experimental, fixed-size offline cursor format. The SHA-256 seal detects
 * accidental corruption; it does not authenticate issuer authority. No
 * production reader, writer or durable publisher selects this record. */
#define REFFS_V4_TRUSTED_CURSOR_BODY_LEN 76U
#define REFFS_V4_TRUSTED_CURSOR_RECORD_LEN 108U

struct reffs_v4_trusted_cursor_record {
	struct reffs_v4_trusted_token_cursor cursor;
	uint8_t store_id[16];
	uint8_t super_id[16];
};

struct reffs_v4_trusted_cursor_scope {
	uint8_t issuer_id[16];
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t minimum_next_other[REFFS_V4_TRUSTED_OTHER_LEN];
};

/* Exact-version codec. On refusal, caller output and length are unchanged.
 * The caller must separately bind issuer_id to authenticated policy and
 * serialize/durably publish an advanced cursor before token exposure. */
int reffs_v4_trusted_cursor_encode(
	const struct reffs_v4_trusted_cursor_record *record, uint8_t *bytes,
	size_t capacity, size_t *written);
int reffs_v4_trusted_cursor_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_trusted_cursor_record *record);

/* Pure recovery check against a caller-supplied scope and retained floor.
 * The caller must independently establish their authority and durability. */
int reffs_v4_trusted_cursor_recovery_check(
	const struct reffs_v4_trusted_cursor_record *record,
	const struct reffs_v4_trusted_cursor_scope *scope);

/* Pure offline reservation plan for one externally established issuer.
 * The caller must durably publish next_cursor under its serialized issuer
 * authority before exposing stateid_out. This function proves neither that
 * authority nor persistence. next_cursor may equal current, but stateid_out
 * must not overlap either cursor. All outputs stay unchanged on failure. */
int reffs_v4_trusted_token_next_plan(
	const struct reffs_v4_trusted_token_cursor *current,
	const uint8_t common_stateid[16],
	struct reffs_v4_trusted_token_cursor *next_cursor,
	uint8_t stateid_out[16]);

struct reffs_v4_trusted_grant_entry {
	uint8_t deviceid[16];
	uint8_t stateid[16]; /* exact trusted wire stateid, seqid zero */
	uint32_t client_tag; /* ffv2m_client_id, not a principal */
	uint32_t filehandle_len;
	uint8_t filehandle[REFFS_V4_TRUSTED_GRANT_MAX_FH];
};

/* Offline all-or-nothing extraction from one retained REPLICATED body.
 * The caller retains grant's store/file birth, clientid, common layout
 * stateid, range and iomode as the plan's context. The entries describe
 * only selected physical members; they are not registered grants. On any
 * refusal, entries and *entry_count are unchanged. */
int reffs_v4_trusted_grant_plan(const struct reffs_v4_issued_layout *grant,
				struct reffs_v4_trusted_grant_entry *entries,
				size_t capacity, size_t *entry_count);

/* Validate the bounded issuer shape that the offline return binder can
 * later interpret. This checks the exact body without publishing a grant
 * or assuming all mirrors use one checksum algorithm. */
int reffs_v4_issued_layout_body_supported(
	const struct reffs_v4_issued_layout *grant);

/* Offline V4 check of a complete nonempty FILE return against the exact
 * retained grant body. The caller owns all inputs and serialization. This
 * does not publish a batch, release a layout, or authorize an MDS ACK. */
int reffs_v4_grant_return_bind(const struct reffs_v4_issued_layout *grant,
			       const struct reffs_v4_ioerr_batch *batch,
			       const uint8_t *raw_body, size_t raw_body_len,
			       const struct reffs_v4_ioerr_receipt *receipts,
			       size_t receipt_count, size_t receipt_seal_bytes);

/* Offline conversion of a complete nonempty ffv2_layoutreturn4 body into
 * ordered receipt tuples. batch supplies store/super/file/inode identity;
 * success sets its body digest, count and receipt_seals pointer to seals_out.
 * All caller outputs remain unchanged on refusal. The existing grant binder
 * must still validate these tuples against a retained issued layout; this
 * function neither publishes them nor authorizes an MDS ACK. */
int reffs_v4_grant_return_collect(const uint8_t *raw_body, size_t raw_body_len,
				  struct reffs_v4_ioerr_batch *batch,
				  struct reffs_v4_ioerr_receipt *receipts_out,
				  size_t receipt_capacity, uint8_t *seals_out,
				  size_t seal_capacity);

/* The wire FILE return has no grant serial. Select one retained issued grant
 * by its complete return identity, then validate its body and receipts. The
 * caller provides a batch with grant_serial == 0 and owns all inputs. Refuse
 * ambiguous identities even when only one grant body would bind. On failure,
 * leave selected_serial unchanged. This is offline only and does not ACK. */
int reffs_v4_grant_return_select(const struct reffs_v4_issued_layout *grants,
				 size_t grant_count,
				 const struct reffs_v4_ioerr_batch *batch,
				 const uint8_t *raw_body, size_t raw_body_len,
				 const struct reffs_v4_ioerr_receipt *receipts,
				 size_t receipt_count,
				 size_t receipt_seal_bytes,
				 uint64_t *selected_serial);

/* Offline one-step raw-body collection plus unique issued-grant binding.
 * batch supplies the return's trusted identity/range and grant_serial == 0;
 * its digest, count, seals pointer and selected serial are published together
 * with ordered receipts only on success. Caller output regions must not
 * overlap. No file I/O, custody publication, return ACK or repair. */
int reffs_v4_grant_return_prepare(const struct reffs_v4_issued_layout *grants,
				  size_t grant_count, const uint8_t *raw_body,
				  size_t raw_body_len,
				  struct reffs_v4_ioerr_batch *batch,
				  struct reffs_v4_ioerr_receipt *receipts_out,
				  size_t receipt_capacity, uint8_t *seals_out,
				  size_t seal_capacity);

/* Cold join after the raw body is gone: validate sealed receipt tuples and
 * exact grant membership. This does not re-prove the original raw body digest
 * or authorize repair; that was checked at batch publication. */
int reffs_v4_grant_receipts_bind(const struct reffs_v4_issued_layout *grant,
				 const struct reffs_v4_ioerr_batch *batch,
				 const struct reffs_v4_ioerr_receipt *receipts,
				 size_t receipt_count,
				 size_t receipt_seal_bytes);

#endif
