/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_EDGE_H
#define _REFFS_V4_ROCKSDB_EDGE_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_rocksdb_birth_index.h"

#define REFFS_V4_ROCKSDB_EDGE_KEY_LEN 31U
#define REFFS_V4_ROCKSDB_EDGE_MAX_NAME 255U
#define REFFS_V4_ROCKSDB_EDGE_MIN_LEN 145U
#define REFFS_V4_ROCKSDB_EDGE_MAX_LEN 399U
#define REFFS_V4_ROCKSDB_EDGE_PREPARING 1U
#define REFFS_V4_ROCKSDB_EDGE_ENABLED 2U
#define REFFS_V4_ROCKSDB_EDGE_SET_MAX 64U

/* Provisional per-SB V4-family relationship, not a V1 dirs-CF value.
 * No service lookup or production admission consumes this record. */
struct reffs_v4_rocksdb_edge {
	uint8_t store_id[16];
	uint8_t sb_uuid[16];
	uint8_t parent_birth_id[16];
	uint8_t child_birth_id[16];
	uint64_t parent_inode_no;
	uint64_t child_inode_no;
	uint64_t cookie;
	uint16_t phase;
	uint16_t name_len;
	uint8_t name[REFFS_V4_ROCKSDB_EDGE_MAX_NAME];
};

/* Key: "v4edge:" + parent birth UUID + BE64(cookie), cookie >= 4.
 * Refusal preserves caller outputs. */
int reffs_v4_rocksdb_edge_key_encode(const uint8_t parent_birth_id[16],
				     uint64_t cookie,
				     uint8_t out[REFFS_V4_ROCKSDB_EDGE_KEY_LEN]);
int reffs_v4_rocksdb_edge_key_decode(const uint8_t *key, size_t length,
				     uint8_t parent_birth_id[16],
				     uint64_t *cookie);

/* Fixed 112-byte prefix, exact name bytes (1..255), then SHA-256 seal.
 * The caller retains name bytes and length separately; no NUL terminator is
 * encoded. Refusal preserves out/written or the decoded record. */
int reffs_v4_rocksdb_edge_encode(const struct reffs_v4_rocksdb_edge *record,
				 uint8_t *out, size_t capacity,
				 size_t *written);
int reffs_v4_rocksdb_edge_decode(const uint8_t *bytes, size_t length,
				 struct reffs_v4_rocksdb_edge *record);

/* Identity-only join. The namespace child index and expected parent birth
 * must come from independently validated sources. A match neither proves a
 * complete graph nor advances the namespace index to PUBLISHED. */
int reffs_v4_rocksdb_edge_identity_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_parent_ino,
	const uint8_t expected_parent_birth_id[16],
	const struct reffs_v4_rocksdb_birth_index *child_index,
	const uint8_t *edge_key, size_t edge_key_length,
	const struct reffs_v4_rocksdb_edge *edge);

struct reffs_v4_rocksdb_edge_member {
	struct reffs_v4_rocksdb_birth_index child;
	struct reffs_v4_rocksdb_edge edge;
	uint8_t key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
};

/* Pure bounded sibling-set check over independently retained index, key and
 * edge values. This does not establish that a database snapshot is complete
 * or authorize lookup, recovery, or production admission. */
int reffs_v4_rocksdb_edge_set_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_edge_member *members, size_t count,
	size_t *validated_count);

#endif
