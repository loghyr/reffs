/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_BIRTH_INDEX_H
#define _REFFS_V4_ROCKSDB_BIRTH_INDEX_H

#include <stddef.h>
#include <stdint.h>

#define REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN 128U
#define REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN 27U
#define REFFS_V4_ROCKSDB_BIRTH_RESERVED 1U
#define REFFS_V4_ROCKSDB_BIRTH_PUBLISHED 2U
#define REFFS_V4_ROCKSDB_BIRTH_TOMBSTONED 3U

/* Candidate namespace index value. A decoded record does not prove that
 * allocation_serial was issued uniquely or that a dependent per-SB record
 * was published. No backend writer or production admission uses this codec. */
struct reffs_v4_rocksdb_birth_index {
	uint8_t store_id[16];
	uint8_t sb_uuid[16];
	uint8_t birth_id[16];
	uint64_t sb_id;
	uint64_t inode_no;
	uint64_t allocation_serial;
	uint16_t phase;
};

/* Namespace V4 family key: "v4birth-id:" plus the 16 raw birth-ID bytes.
 * Decode and value decode publish outputs only after complete validation. */
int reffs_v4_rocksdb_birth_index_key_encode(const uint8_t birth_id[16],
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN]);
int reffs_v4_rocksdb_birth_index_key_decode(const uint8_t *key,
	size_t length, uint8_t birth_id[16]);
int reffs_v4_rocksdb_birth_index_encode(
	const struct reffs_v4_rocksdb_birth_index *record,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN]);
int reffs_v4_rocksdb_birth_index_decode(const uint8_t *bytes,
	size_t length, struct reffs_v4_rocksdb_birth_index *record);

#endif
