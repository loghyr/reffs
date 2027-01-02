/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_DIRECTORY_INODE_H
#define _REFFS_V4_ROCKSDB_DIRECTORY_INODE_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_inode_codec.h"
#include "reffs/v4_rocksdb_edge.h"

#define REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN 256U
#define REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN \
	(REFFS_V4_ROCKSDB_DIR_INODE_MIN_LEN + REFFS_V4_INODE_MAX_LABEL)
#define REFFS_V4_ROCKSDB_DIR_PREPARING 1U
#define REFFS_V4_ROCKSDB_DIR_ENABLED 2U

/* Provisional non-root directory format. The selected root and regular-file
 * records retain their separate encodings. No backend selects these bytes. */
struct reffs_v4_rocksdb_directory_inode {
	uint8_t store_id[16];
	uint8_t sb_uuid[16];
	uint8_t birth_id[16];
	uint8_t parent_birth_id[16];
	uint64_t inode_no;
	uint64_t revision;
	uint16_t phase;
	struct reffs_v4_inode_metadata metadata;
};

/* Refusal leaves caller output and length unchanged. */
int reffs_v4_rocksdb_directory_inode_encode(
	const struct reffs_v4_rocksdb_directory_inode *record, uint8_t *out,
	size_t capacity, size_t *written);
int reffs_v4_rocksdb_directory_inode_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_directory_inode *record);

/* Pure join of independently supplied namespace, SB, parent/child indices,
 * edge key/value, and decoded child. It neither proves the parent's inode
 * type nor a complete graph and does not publish or admit any object. */
int reffs_v4_rocksdb_directory_inode_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_birth_index *child,
	const uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN],
	const struct reffs_v4_rocksdb_edge *edge,
	const struct reffs_v4_rocksdb_directory_inode *directory);

#endif
