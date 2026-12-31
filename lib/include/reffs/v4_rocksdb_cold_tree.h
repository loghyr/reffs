/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_COLD_TREE_H
#define _REFFS_V4_ROCKSDB_COLD_TREE_H

#include <stddef.h>

#include "reffs/v4_rocksdb_directory_inode.h"
#include "reffs/v4_rocksdb_root_inode.h"
#include "reffs/v4_rocksdb_root_inode_v2.h"

#define REFFS_V4_ROCKSDB_COLD_TREE_MAX_NODES \
	(1U + REFFS_V4_ROCKSDB_EDGE_SET_MAX)

enum reffs_v4_rocksdb_cold_node_kind {
	REFFS_V4_ROCKSDB_COLD_ROOT = 1,
	REFFS_V4_ROCKSDB_COLD_DIRECTORY,
	REFFS_V4_ROCKSDB_COLD_FILE,
	REFFS_V4_ROCKSDB_COLD_ROOT_V2,
};

struct reffs_v4_rocksdb_cold_node {
	struct reffs_v4_rocksdb_birth_index index;
	struct reffs_v4_rocksdb_birth birth;
	enum reffs_v4_rocksdb_cold_node_kind kind;
	union {
		struct reffs_v4_rocksdb_root_inode root;
		struct reffs_v4_rocksdb_root_inode_v2 root_v2;
		struct reffs_v4_rocksdb_directory_inode directory;
		struct reffs_v4_inode_record file;
	} inode;
};

/* Pure check of a caller-held complete, enabled tree with one selected root.
 * This prototype does not support hard links, tombstones or PREPARING nodes.
 * The caller must independently prove the namespace index and per-SB rows
 * complete and stable; success is neither a DB scan nor service admission.
 * On refusal, validated_nodes remains unchanged. */
int reffs_v4_rocksdb_cold_tree_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_cold_node *nodes, size_t node_count,
	const struct reffs_v4_rocksdb_edge_member *edges, size_t edge_count,
	size_t *validated_nodes);

#endif
