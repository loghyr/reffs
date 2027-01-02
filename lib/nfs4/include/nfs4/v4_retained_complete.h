/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_RETAINED_COMPLETE_H
#define _REFFS_NFS4_V4_RETAINED_COMPLETE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_checksum_plan.h"
#include "reffs/v4_native_binding.h"
#include "reffs/v4_retained_root_codec.h"

/* Offline owner of a fully checked selected retained root. The native owner
 * holds the V2 root lock and exact backend/state directories until close.
 * The manifest is caller-owned through this object. Neither this handle nor
 * an ENABLED disk marker admits production I/O. */
struct reffs_v4_retained_owner {
	struct reffs_v4_native_root_owner native;
	struct reffs_v4_retained_manifest *manifest;
};

/* "file-" + 16 inode hex digits + '-' + 32 birth-ID digits + NUL. */
#define REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN 55U

struct reffs_v4_retained_file_child {
	int dirfd;
	char name[REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN];
	struct reffs_v4_inode_record inode;
	struct reffs_v4_retained_manifest *manifest;
};

struct reffs_v4_retained_file_identity {
	char name[REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN];
	uint64_t inode_no;
	uint8_t file_id[16];
	/* Copied from the completely checked selected manifest. This snapshot
	 * does not pin a later version or admit production format selection. */
	uint8_t manifest_id[16];
	uint64_t manifest_sequence;
	uint64_t high_water;
	uint32_t nominal_stride;
	uint32_t checksum_algorithm;
};

/* Offline root-wide discovery of complete ENABLED per-file roots. All
 * non-dot root entries count toward max_entries. A malformed file child,
 * incomplete selected root, duplicate birth UUID or inode lookup number,
 * legacy top-level inode/CURRENT, or short output refuses the entire result.
 * The caller serializes the root and all children throughout; this does not
 * admit production I/O. */
int reffs_v4_retained_file_discover_store(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, size_t max_entries, uint32_t max_rows,
	struct reffs_v4_retained_file_identity *out, size_t capacity,
	size_t *count);

/* Open one existing per-file child beneath an externally serialized, held
 * V4 state root. Validate its complete ENABLED inode/CURRENT/manifest and
 * exact birth identity before publishing the retained fd and manifest.
 * The caller keeps the root owner alive, and rechecks both paths before later
 * use. Refusal leaves *child unchanged. This neither creates a file root nor
 * admits production I/O or return custody. */
int reffs_v4_retained_file_child_open(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, uint64_t inode_no, const uint8_t file_id[16],
	uint32_t max_rows, struct reffs_v4_retained_file_child *child);
/* Resolve the 64-byte V4 candidate handle under the held POSIX sb_1 root.
 * The root pins the store identity absent from the compact handle. This is
 * a cold identity join, not a production GETFH/PUTFH or I/O admission path.
 * Refusal leaves *child unchanged. */
int reffs_v4_retained_file_child_open_handle(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const uint8_t *handle_bytes, size_t handle_len,
	uint32_t max_rows, struct reffs_v4_retained_file_child *child);
int reffs_v4_retained_file_child_recheck(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_retained_file_child *child);
int reffs_v4_retained_file_child_close(
	struct reffs_v4_retained_file_child *child);

/* Offline publication of a new empty per-file root under an already held
 * ENABLED store. The caller supplies a fresh PREPARING birth identity and
 * matching empty manifest, and serializes the store root. The child name
 * must be absent. If the directory becomes visible, *created_visible stays
 * true on every later failure; retained files require explicit cold
 * adjudication and are never removed here. Success opens the complete
 * ENABLED child. No production file creation, I/O or grant is admitted. */
int reffs_v4_retained_file_child_publish_empty_offline(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_inode_record *preparing_inode,
	const struct reffs_v4_retained_manifest *manifest,
	bool *created_visible, struct reffs_v4_retained_file_child *child);

int reffs_v4_retained_file_sync_root(int dirfd);

/* Open a complete root under the held native lock. All referenced generation
 * objects must validate before *owner changes. The state directory is the
 * inode/manifest/object directory for this provisional offline layout. */
int reffs_v4_retained_owner_open(const char *backend_path,
				 const char *state_path, const char *inode_name,
				 uint64_t inode_no, uint32_t max_rows,
				 struct reffs_v4_retained_owner *owner);

/* Release the manifest and all held descriptors, root lock last. */
int reffs_v4_retained_owner_close(struct reffs_v4_retained_owner *owner);

struct reffs_v4_retained_read_batch {
	struct reffs_v4_read_prefix_plan prefix;
	struct reffs_v4_read_entry_plan *entries;
	uint8_t **owned_bytes; /* one owned object or hole buffer per entry */
};

/* Assemble an offline global read from the visible generation in each row,
 * or a synthetic hole when there is no visible generation or predecessor.
 * Private successors are never global read choices. A predecessor-only row
 * is refused pending a separate visibility rule. The owner must
 * remain held, and the caller must serialize its state directory through the
 * call. The helper checks held path identities before and after assembly, but
 * does not authorize production I/O or encode a wire reply. The prefix uses
 * the caller-measured empty successful COMPOUND size and response limit.
 * Refusal leaves *result unchanged; success transfers owned buffers to it.
 * Call reffs_v4_retained_read_batch_free on every successful result. */
int reffs_v4_retained_read_batch_at(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path, uint64_t offset, uint32_t requested_count,
	uint64_t empty_response_bytes, uint64_t response_limit,
	struct reffs_v4_retained_read_batch *result);
void reffs_v4_retained_read_batch_free(
	struct reffs_v4_retained_read_batch *batch);

/* Read-only cold inspection of one selected provisional V4 root and every
 * referenced immutable generation. The caller externally serializes and
 * retains both directories for the entire call. The returned manifest is
 * caller-owned; all other outputs are values. Refusal leaves every output
 * unchanged. This neither publishes ENABLED nor admits production I/O. */
int reffs_v4_retained_complete_inspect_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

/* Offline variant using a caller-held exclusive native V2 root descriptor.
 * The caller retains that root and both state directories through the call.
 * It does not admit production I/O. */
int reffs_v4_retained_complete_inspect_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	uint32_t max_rows, struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

/* Read-only completeness check for an in-memory candidate selector and
 * sealed manifest, independent of the on-disk CURRENT. The caller supplies
 * a separately validated ENABLED inode and serializes the object directory
 * throughout. Every nonzero visible, successor and predecessor reference
 * must cold-join its immutable object. This neither selects the candidate
 * nor establishes grant authority or production admission. */
int reffs_v4_retained_candidate_references_check_at(
	int dirfd, const struct reffs_v4_inode_record *inode,
	const uint8_t *candidate_current, size_t current_length,
	const uint8_t *candidate_manifest, size_t manifest_length,
	uint32_t max_rows);

struct reffs_v4_retained_write_stage_inputs {
	int dirfd;
	const char *inode_name;
	const char *manifest_temp_name;
	const uint8_t *store_id;
	const uint8_t *super_id;
	uint64_t inode_no;
	const uint8_t *old_current;
	size_t old_current_length;
	const uint8_t *old_manifest;
	size_t old_manifest_length;
	const uint8_t *successor_manifest;
	size_t successor_manifest_length;
	uint32_t max_rows;
	const uint64_t *changed_indices;
	const chunk_owner4 *owners;
	uint32_t changed_count;
	bool guard_check;
	uint32_t expected_guard_generation;
	uint32_t expected_guard_writer;
	uint32_t writer_client_id;
};

/* Offline composition of the exact old-basis WRITE stager and full candidate
 * generation-reference check. Only an EMPTY or COMMITTED row without an
 * existing successor may acquire a PENDING successor here; same-writer
 * PENDING replacement and direct activation need separate paths. The new
 * object's predecessor must name the prior visible generation. Missing or
 * damaged references refuse before any manifest creation. A post-stage
 * failure preserves *manifest_linked to report final-name visibility, but
 * never publishes planned_current. The caller serializes the directory
 * through the whole call. The checked guard must match the selected row;
 * the candidate must carry the assigned next guard, writer identity, and
 * each changed index's requested full owner triple.
 * -EAGAIN is a private CAS refusal, not a wire status. CURRENT remains
 * unchanged; grant, response, and production admission are separate. */
int reffs_v4_retained_write_manifest_stage_checked_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Offline composition through the CURRENT selection point. Recheck the
 * candidate and old basis under the caller's exclusive serializer; stage the
 * successor manifest if the old selector remains current, then replace it.
 * An exact selected retry succeeds after complete revalidation and sync.
 * *selection_visible reports a post-replacement failure, which requires
 * cold adjudication and forbids a failed-slot response. selected_current is
 * unchanged unless the full operation succeeds. No grant or wire admission. */
int reffs_v4_retained_write_select_checked_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	const char *current_temp_name, bool *manifest_linked,
	bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Offline WRITE selection with an exact request-to-successor preflight.
 * Every changed index must be covered by the supplied CHUNK_WRITE request.
 * The caller holds the directory serializer across this entire call and
 * independently establishes the writer grant. No wire I/O is admitted. */
int reffs_v4_retained_write_select_request_checked_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	const CHUNK_WRITE4args *request, const char *current_temp_name,
	bool *manifest_linked, bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Preallocate a complete post-decision result before selecting a candidate.
 * NFS4_OK positions must be exactly the changed set; this PENDING-only path
 * cannot claim direct activation. With no accepted positions, including a
 * zero-payload request, a complete selected old root and exact old selector
 * are checked, then the full result is returned without staging or replacing
 * CURRENT. A supplied request-checksum mismatch requires NFS4ERR_IO in its
 * result slot. The caller supplies durable decisions, applied stability and
 * a store verifier, then holds the directory serializer throughout. A
 * post-replacement failure leaves the result unchanged and requires cold
 * review. */
int reffs_v4_retained_write_select_result_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	const CHUNK_WRITE4args *request,
	const struct reffs_v4_write_result_entry *entries, size_t entry_count,
	stable_how4 committed, const uint8_t verifier[NFS4_VERIFIER_SIZE],
	uint64_t response_budget, const char *current_temp_name,
	bool *manifest_linked, bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN],
	CHUNK_WRITE4res *result);

struct reffs_v4_retained_lifecycle_check_inputs {
	int dirfd;
	const struct reffs_v4_inode_record *inode;
	const uint8_t *old_current;
	size_t old_current_length;
	const uint8_t *old_manifest;
	size_t old_manifest_length;
	const uint8_t *next_manifest;
	size_t next_manifest_length;
	uint32_t max_rows;
	enum reffs_v4_retained_lifecycle_step step;
	const uint64_t *changed_indices;
	const chunk_owner4 *owners;
	uint32_t changed_count;
};

/* Offline lifecycle candidate preflight: exact row transition, complete
 * referenced objects, and each changed generation's full owner triple and
 * predecessor. The caller still proves that old_current is selected and
 * that the request has live authorization. No file is published here.
 * Refusal leaves planned_current unchanged. */
int reffs_v4_retained_lifecycle_candidate_check_at(
	const struct reffs_v4_retained_lifecycle_check_inputs *inputs,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Offline lifecycle publication under one caller-owned directory serializer.
 * The checked candidate is staged, then CURRENT is atomically replaced. An
 * exact already-selected retry is rechecked. selection_visible is true once
 * replacement may have happened, including on a later refusal; never infer
 * an unchanged per-item outcome from such a failure. No grant or wire caller. */
int reffs_v4_retained_lifecycle_select_checked_at(
	const struct reffs_v4_retained_lifecycle_check_inputs *inputs,
	const char *inode_name, const char *manifest_temp_name,
	const char *current_temp_name, bool *manifest_linked,
	bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* The caller supplies a trusted inode basename and expected superblock
 * number. A V2 handle is only a lookup key; its unkeyed digest is not
 * admission authority. The complete root and the handle's identities,
 * including the birth UUID, must both validate. On any refusal, all
 * outputs remain unchanged. No production GETFH/PUTFH path calls this. */
int reffs_v4_retained_complete_resolve_handle_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, const uint8_t *handle_bytes, size_t handle_len,
	uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

int reffs_v4_retained_complete_resolve_handle_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, const uint8_t *handle_bytes,
	size_t handle_len, uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

#endif
