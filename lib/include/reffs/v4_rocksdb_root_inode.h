/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_ROOT_INODE_H
#define _REFFS_V4_ROCKSDB_ROOT_INODE_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_rocksdb_birth_index.h"

#define REFFS_V4_ROCKSDB_ROOT_INODE_LEN 144U
#define REFFS_V4_ROCKSDB_ROOT_PREPARING 1U
#define REFFS_V4_ROCKSDB_ROOT_ENABLED 2U

/* Root-specific provisional directory record. It does not replace V1
 * inode_disk or define a general directory-inode format. */
struct reffs_v4_rocksdb_root_inode {
	uint8_t store_id[16];
	uint8_t sb_uuid[16];
	uint8_t birth_id[16];
	uint64_t inode_no;
	uint64_t revision;
	uint32_t mode;
	uint32_t nlink;
	uint16_t phase;
};

/* Fixed 144-byte sealed record. Root's parent inode is self, encoded at
 * offset 72. Refusal leaves caller output unchanged. */
int reffs_v4_rocksdb_root_inode_encode(
	const struct reffs_v4_rocksdb_root_inode *record,
	uint8_t out[REFFS_V4_ROCKSDB_ROOT_INODE_LEN]);
int reffs_v4_rocksdb_root_inode_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_root_inode *record);

/* A caller-held namespace parent index must be independently validated
 * against the namespace DB before this identity join can be trusted. */
int reffs_v4_rocksdb_root_inode_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *parent_index,
	const struct reffs_v4_rocksdb_root_inode *root);

#endif
