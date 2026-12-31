/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_RETURN_DIRECTORY_H
#define _NFS4_V4_RETURN_DIRECTORY_H

#include <stdbool.h>

#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_issued_layout.h"
#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_return_scope.h"

/* "return-" + 16 inode hex digits + '-' + 32 birth-ID digits + NUL. */
#define REFFS_V4_RETURN_DIRECTORY_NAME_LEN 57U

/* Offline child of a held retained root. The owner must outlive this fd.
 * This path is a namespace, not a grant or acceptance receipt. */
struct reffs_v4_return_directory {
	int dirfd;
	char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN];
};

struct reffs_v4_return_child {
	char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN];
	struct reffs_v4_return_scope scope;
};

/* Discover every scoped return child beneath the held state root, including
 * files outside the selected inode's namespace. The caller serializes that
 * root for the whole call. max_entries bounds all non-dot directory entries;
 * capacity bounds return children. A malformed return name, missing scope,
 * changed child, or short output refuses the whole inventory. Outputs remain
 * unchanged on refusal. A valid child still needs a complete inode/root join
 * and per-child record inventory before it can enter recovery. */
int reffs_v4_return_directory_discover_store(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path, size_t max_entries,
	struct reffs_v4_return_child *out, size_t capacity, size_t *count);

/* Compatibility form for an already held selected-file owner. */
int reffs_v4_return_directory_discover(
	const struct reffs_v4_retained_owner *owner,
	const char *backend_path, const char *state_path, size_t max_entries,
	struct reffs_v4_return_child *out, size_t capacity, size_t *count);

/* Join one discovered, scoped custody child to an already checked V4 file
 * child under the same held root. Only an existing directory is opened.
 * The root and both child paths must stay caller-serialized. A successful
 * join neither inventories records nor grants repair or return ACK authority.
 * Refusal leaves *directory unchanged. */
int reffs_v4_return_directory_open_joined(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	struct reffs_v4_return_directory *directory);
int reffs_v4_return_directory_recheck_joined(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory);

/* Open an existing child, or create and sync one under caller serialization.
 * A newly created child remains visible if a later step fails; in that case
 * *created_visible is true and *directory is unchanged. Existing children
 * are never replaced. This does not admit production issuance or return ACK. */
int reffs_v4_return_directory_open(const struct reffs_v4_retained_owner *owner,
				   const char *backend_path,
				   const char *state_path, bool create,
				   struct reffs_v4_return_directory *directory,
				   bool *created_visible);

/* Compare the held child with its current name under the held state root. */
int reffs_v4_return_directory_recheck(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory);

/* Cold inventory under a held, checked V4 owner and its selected child.
 * The child must contain a durable scope.rec matching that owner's state ID.
 * The caller serializes the child for the full call. All outputs remain
 * unchanged if either path check or record validation refuses the inventory.
 * A successful inventory grants no return ACK or repair authority. */
int reffs_v4_return_directory_inventory(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], bool *accepted_out,
	size_t capacity, size_t *count);

struct reffs_v4_repair_obligation {
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	uint64_t grant_serial;
	uint32_t ordinal;
	struct reffs_v4_ioerr_receipt report;
};

/* Read every accepted return's exact retained error reports under the held
 * owner. Include batch provenance and original report ordinal, preserving
 * duplicate reports. No repair or discharge authority is assigned here.
 * Each report carries the retained batch's grant serial so recovery can
 * correlate it with the separately inventoried issued grant. The caller
 * serializes the directory throughout. Corrupt evidence or short
 * output refuses all results with *count and the array unchanged. This is
 * offline inventory only. */
int reffs_v4_return_directory_obligations(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes, struct reffs_v4_repair_obligation *out,
	size_t capacity, size_t *count);

/* Cold accepted-report inventory through an exact held file/return child
 * join. Stages results until both path identities recheck. The caller
 * serializes the root and both children; refusal leaves *out and *count
 * unchanged. No repair scheduling or discharge authority follows. */
int reffs_v4_return_directory_obligations_joined(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes, struct reffs_v4_repair_obligation *out,
	size_t capacity, size_t *count);

struct reffs_v4_store_obligation {
	struct reffs_v4_return_scope scope;
	struct reffs_v4_repair_obligation obligation;
};

/* Offline, root-wide cold inventory. Every return child must join to one
 * complete ENABLED per-file root; an orphan or damaged later child refuses
 * the entire result. Each accepted report retains its scope, batch, and
 * ordinal. The caller serializes the root and all children throughout and
 * retains the store owner. Outputs remain unchanged on refusal. No repair
 * or production admission authority follows from success. */
int reffs_v4_return_directory_obligations_store(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	size_t max_state_entries, size_t max_children, uint32_t max_rows,
	size_t max_child_entries, size_t max_batch_bytes,
	struct reffs_v4_store_obligation *out, size_t capacity, size_t *count);

struct reffs_v4_store_cold_limits {
	size_t max_state_entries;
	size_t max_file_children;
	size_t max_return_children;
	uint32_t max_rows;
	size_t max_return_entries;
	size_t max_batch_bytes;
};

/* Offline union of the complete per-file root and accepted return scans.
 * A file without a return child is still checked; an orphan return still
 * refuses. The caller serializes the root and every child through both
 * scans. Either refusal leaves both arrays and counts unchanged. Success
 * assigns no repair, discharge, return ACK, or live admission authority. */
int reffs_v4_store_cold_inventory(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_store_cold_limits *limits,
	struct reffs_v4_retained_file_identity *files, size_t file_capacity,
	size_t *file_count, struct reffs_v4_store_obligation *obligations,
	size_t obligation_capacity, size_t *obligation_count);

struct reffs_v4_store_grant {
	struct reffs_v4_return_scope scope;
	struct reffs_v4_issued_layout grant;
};

/* Offline inventory of all issued grants in scoped return children. Each
 * grant.body points to its fixed-size caller-owned body slot on success.
 * The complete child record inventory and exact file/return join are checked
 * before publication. The caller serializes the store and every child;
 * refusal leaves outputs, body slots, and *count unchanged. A retained grant
 * is not proof that its LAYOUTGET reply reached a client. */
int reffs_v4_store_grants_cold_inventory(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_store_cold_limits *limits,
	struct reffs_v4_store_grant *out, size_t capacity,
	uint8_t *body_slots, size_t body_bytes, size_t *count);

/* One offline caller-serialized checkpoint of complete file roots, accepted
 * return obligations, and all issued grants. Arrays and distinct counts are
 * published together only after every component and root recheck succeeds.
 * The three output arrays and body slots must be disjoint. A successful
 * checkpoint does not establish client receipt, repair, or live admission. */
int reffs_v4_store_cold_snapshot(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_store_cold_limits *limits,
	struct reffs_v4_retained_file_identity *files, size_t file_capacity,
	size_t *file_count, struct reffs_v4_store_obligation *obligations,
	size_t obligation_capacity, size_t *obligation_count,
	struct reffs_v4_store_grant *grants, size_t grant_capacity,
	uint8_t *grant_body_slots, size_t grant_body_bytes,
	size_t *grant_count);

int reffs_v4_return_directory_close(struct reffs_v4_return_directory *directory);

/* Publish the directory's exact V4 owner identity before any grant record.
 * The caller serializes both directories and supplies an absent temporary
 * basename. A visible final record after a later failure is not a durability
 * receipt. This offline helper does not admit service issuance. */
int reffs_v4_return_directory_publish_scope(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, bool *linked);

/* Offline scope publication bound to a complete held file child. The caller
 * serializes the store and children; a post-link failure keeps *linked true.
 * This does not authorize live grant issuance. */
int reffs_v4_return_directory_publish_scope_file_offline(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, bool *linked);

/* Offline issued-grant publication under the same held owner and scoped
 * directory used for later return acceptance. Existing custody is inventoried
 * before and after, and the exact published grant is read back. The caller
 * serializes both directories throughout and preserves any post-link failure
 * for recovery. Success does not authorize a live LAYOUTGET grant. */
int reffs_v4_return_directory_publish_grant_offline(
	const struct reffs_v4_retained_owner *owner,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, const struct reffs_v4_issued_layout *grant,
	size_t max_entries, bool *linked);

/* Offline grant publication through an exact held file/return join. A
 * visible grant after a later failure remains uncertain for cold recovery;
 * *linked reports that visibility. Success does not enable LAYOUTGET. */
int reffs_v4_return_directory_publish_grant_joined_offline(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, const struct reffs_v4_issued_layout *grant,
	size_t max_entries, bool *linked);

/* Read-only offline plan from the complete retained grant set for one exact
 * file/return join. The caller must retain every issued record and serialize
 * the child through later publication. Refusal leaves *next_serial unchanged;
 * success does not allocate a serial or authorize a live LAYOUTGET. */
int reffs_v4_return_directory_next_grant_serial_joined(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory,
	size_t max_entries, size_t max_batch_bytes, size_t max_grants,
	uint64_t *next_serial);

struct reffs_v4_return_acceptance {
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	uint64_t grant_serial;
	uint32_t receipt_count;
};

/* Offline, caller-serialized join of a held owner, complete bounded grant
 * inventory, exact nonempty raw body, immutable receipts/batch and accepted
 * outcome. The scope and owner paths are checked before and after. A zero
 * return means the outcome was read back from the scoped directory; it does
 * not authorize a live LAYOUTRETURN ACK or repair discharge. Refusal leaves
 * *acceptance unchanged. Link flags report new final links even if a later
 * step fails; false flags do not prove that no temporary/receipt files were
 * written. Preserve all failed artifacts for explicit recovery disposition.
 * The caller retains the owner and directory and serializes both throughout. */
int reffs_v4_return_directory_accept_offline(
	const struct reffs_v4_retained_owner *owner,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_prefix, const char *outcome_temp_name,
	const struct reffs_v4_ioerr_batch *proposed,
	const uint8_t *raw_body, size_t raw_body_len,
	size_t max_entries, size_t max_grants,
	struct reffs_v4_return_acceptance *acceptance,
	bool *batch_linked, bool *outcome_linked);

/* Offline acceptance through a complete held per-file root and its exact
 * scoped return child. Both child identities are rechecked around the
 * existing stage. Link flags still expose uncertain visible publication;
 * *acceptance changes only after the final join. No live MDS ACK follows. */
int reffs_v4_return_directory_accept_joined_offline(
	const struct reffs_v4_native_root_owner *root,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory,
	const char *temp_prefix, const char *outcome_temp_name,
	const struct reffs_v4_ioerr_batch *proposed,
	const uint8_t *raw_body, size_t raw_body_len,
	size_t max_entries, size_t max_grants,
	struct reffs_v4_return_acceptance *acceptance,
	bool *batch_linked, bool *outcome_linked);

/* Offline fixture fault seam. Normal definition calls fsync(2). */
int reffs_v4_return_directory_sync_dir(int dirfd);

#endif
