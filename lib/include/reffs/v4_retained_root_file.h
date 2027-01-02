/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_RETAINED_ROOT_FILE_H
#define _REFFS_V4_RETAINED_ROOT_FILE_H

#include <stdbool.h>
#include <stdint.h>

#include "reffs/v4_retained_root_codec.h"

#define REFFS_V4_RETAINED_MANIFEST_NAME_LEN 42U

/* Candidate-only immutable filename from one nonzero manifest UUID. */
int reffs_v4_retained_manifest_name(
	const uint8_t manifest_id[16],
	char name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN]);

/* Read one complete candidate root from a caller-owned, serialized directory.
 * Names must be distinct basenames. Missing inode returns -ENOENT; missing
 * CURRENT or manifest returns -EBADMSG for ENABLED, -ENOENT for PREPARING.
 * Outputs stay unchanged on refusal. This does not choose a manifest name,
 * validate referenced objects, or admit production I/O. */
int reffs_v4_retained_root_read_at(
	int dirfd, const char *inode_name, const char *current_name,
	const char *manifest_name, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

/* Offline provisional naming: "manifest-" plus 32 lowercase hex UUID digits.
 * Read only the manifest named by the sealed CURRENT record. Other files in
 * the directory cannot win by sequence or filename enumeration. */
int reffs_v4_retained_root_select_at(
	int dirfd, const char *inode_name, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

/* Offline initial publication under a caller-owned, serialized directory.
 * The PREPARING inode and empty manifest must match exactly. Publish the
 * immutable manifest before CURRENT. Existing exact bytes are a retry;
 * conflicting bytes refuse. Flags report newly visible final names after
 * post-link failure. A retained temporary name needs explicit disposition.
 * This neither publishes ENABLED nor admits production I/O. */
int reffs_v4_retained_root_publish_initial_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const char *current_temp_name, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no,
	const uint8_t *manifest_bytes, size_t manifest_length,
	bool *manifest_linked, bool *current_linked);

/* Offline WRITE successor staging under a caller-owned serialized directory.
 * Validate the ENABLED inode, exact old on-disk CURRENT and manifest, and
 * the sealed WRITE successor/delta before publishing only the immutable new
 * manifest. CURRENT is never changed. The caller must independently verify
 * referenced objects and grant context before any later selector replacement.
 * *manifest_linked reports a newly visible final name after post-link failure;
 * a retained temporary name needs explicit disposition. planned_current is
 * unchanged on refusal and is published only after durable stage success.
 * This does not admit production I/O. */
int reffs_v4_retained_write_manifest_stage_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const uint8_t store_id[16], const uint8_t super_id[16],
	uint64_t inode_no, const uint8_t *old_current_bytes,
	size_t old_current_length, const uint8_t *old_manifest_bytes,
	size_t old_manifest_length, const uint8_t *successor_manifest_bytes,
	size_t successor_manifest_length, uint32_t max_rows,
	const uint64_t *changed_indices, uint32_t changed_count,
	bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Check that a caller-held old selector and its manifest are still the
 * exact files selected on disk. The caller serializes the directory across
 * this check and its decision; this neither changes selection nor grants
 * production admission. */
int reffs_v4_retained_basis_check_at(int dirfd, const uint8_t *old_current,
				     size_t old_current_length,
				     const uint8_t *old_manifest,
				     size_t old_manifest_length);

/* Offline FINALIZE/COMMIT manifest stage with an exact old on-disk selector
 * basis. Only the immutable next manifest is linked and synced; CURRENT is
 * unchanged. Referenced-object and owner checks remain caller obligations. */
int reffs_v4_retained_lifecycle_manifest_stage_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const uint8_t store_id[16], const uint8_t super_id[16],
	uint64_t inode_no, const uint8_t *old_current_bytes,
	size_t old_current_length, const uint8_t *old_manifest_bytes,
	size_t old_manifest_length, const uint8_t *next_manifest_bytes,
	size_t next_manifest_length, uint32_t max_rows,
	enum reffs_v4_retained_lifecycle_step step,
	const uint64_t *changed_indices, uint32_t changed_count,
	bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Offline selector replacement under the caller's exclusive directory
 * serializer. The caller must already have validated the old-to-new WRITE
 * transition, all referenced generations and authorization context. The
 * immutable candidate manifest must exist with these exact bytes. A synced
 * distinct temporary CURRENT replaces the old selector atomically. Once
 * replacement is attempted, *selection_visible means selection may be
 * visible, including on a rename, sync or readback failure. Such a failure
 * requires cold adjudication, not rollback or a failed-slot reply. An exact
 * already-selected retry is accepted after sync/readback. A pre-replace
 * failure retains the temp file
 * for explicit disposition and leaves CURRENT unchanged. No service caller. */
int reffs_v4_retained_write_current_replace_at(int dirfd, const char *temp_name,
					       const uint8_t *old_current,
					       const uint8_t *next_current,
					       const uint8_t *next_manifest,
					       size_t next_manifest_length,
					       bool *selection_visible);

/* Offline fault seams; normal definitions call fsync(2). */
int reffs_v4_retained_sync_file(int fd);
int reffs_v4_retained_sync_directory(int dirfd);

#endif
