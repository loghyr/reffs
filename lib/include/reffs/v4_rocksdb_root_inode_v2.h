/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_ROOT_INODE_V2_H
#define _REFFS_V4_ROCKSDB_ROOT_INODE_V2_H

#include "reffs/v4_rocksdb_directory_inode.h"

/* A separate root-specific sealed version. The inner metadata has the same
 * canonical field positions as a non-root directory, but both parent IDs
 * identify the root itself. No backend reads or writes this version yet. */
struct reffs_v4_rocksdb_root_inode_v2 {
	struct reffs_v4_rocksdb_directory_inode inode;
};

#define REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN
#define REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN

int reffs_v4_rocksdb_root_inode_v2_encode(
	const struct reffs_v4_rocksdb_root_inode_v2 *root, uint8_t *out,
	size_t capacity, size_t *written);
int reffs_v4_rocksdb_root_inode_v2_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_root_inode_v2 *root);

/* Pure identity join; the namespace index and per-SB bytes must be
 * independently held and their completeness proved by the caller. */
int reffs_v4_rocksdb_root_inode_v2_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *root_index,
	const struct reffs_v4_rocksdb_root_inode_v2 *root);

/* Pure one-directory parent transition. Both records must already be
 * enabled V2 roots. Only revision, nlink, changeid, ctime and mtime may
 * change; each counter increases by one. This does not publish a root. */
int reffs_v4_rocksdb_root_inode_v2_directory_transition(
	const struct reffs_v4_rocksdb_root_inode_v2 *before,
	const struct reffs_v4_rocksdb_root_inode_v2 *after);

#endif
