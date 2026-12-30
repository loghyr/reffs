/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_RETAINED_ROOT_FILE_H
#define _REFFS_V4_RETAINED_ROOT_FILE_H

#include <stdint.h>

#include "reffs/v4_retained_root_codec.h"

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

#endif
