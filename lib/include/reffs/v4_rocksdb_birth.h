/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_BIRTH_H
#define _REFFS_V4_ROCKSDB_BIRTH_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_rocksdb_binding.h"

#define REFFS_V4_ROCKSDB_BIRTH_LEN 128U
#define REFFS_V4_ROCKSDB_BIRTH_KEY_LEN 16U
#define REFFS_V4_ROCKSDB_BIRTH_PREPARING 1U
#define REFFS_V4_ROCKSDB_BIRTH_ENABLED 2U

/* Provisional all-inode identity, independent of V1 inode_disk. No backend
 * persists or selects these bytes. Revision belongs to this birth record,
 * not the namespace or regular-file metadata revision. */
struct reffs_v4_rocksdb_birth {
	uint8_t store_id[16];
	uint8_t sb_uuid[16];
	uint8_t birth_id[16];
	uint64_t sb_id;
	uint64_t inode_no;
	uint64_t revision;
	uint16_t phase;
};

struct reffs_v4_rocksdb_expected_birth {
	uint64_t inode_no;
	uint8_t birth_id[16];
};

struct reffs_v4_rocksdb_birth_slice {
	const uint8_t *key;
	size_t key_length;
	const uint8_t *value;
	size_t value_length;
};

/* Refusal leaves output unchanged. A successful identity join is not I/O
 * admission and does not prove that a DB record was durably published. */
int reffs_v4_rocksdb_birth_encode(const struct reffs_v4_rocksdb_birth *record,
				  uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN]);
int reffs_v4_rocksdb_birth_decode(const uint8_t *bytes, size_t length,
				  struct reffs_v4_rocksdb_birth *record);
/* Candidate key in the V4 per-SB family: "v4birth:" + BE64(inode_no).
 * These helpers do not read/write a database. Refusal preserves output. */
int reffs_v4_rocksdb_birth_key_encode(
	uint64_t inode_no, uint8_t out[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN]);
int reffs_v4_rocksdb_birth_key_decode(const uint8_t *key, size_t length,
				      uint64_t *inode_no);
int reffs_v4_rocksdb_birth_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_birth_id[16],
	const struct reffs_v4_rocksdb_birth *birth);

/* For a caller-decoded V4 regular file, require the sidecar and inode record
 * to name the same independently expected birth. Identity only: no phase
 * transition, publication or service admission is inferred. */
int reffs_v4_rocksdb_birth_regular_file_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_birth_id[16],
	const struct reffs_v4_rocksdb_birth *birth,
	const struct reffs_v4_inode_record *inode);

/* Check one caller-held complete, ordered per-SB birth-key snapshot against
 * an independently established ordered inode/birth list. max_records bounds
 * allocation and work. The caller must prove both input lists' provenance,
 * completeness and stable lifetime; a match does not establish that proof or
 * admit I/O. On refusal, checked_count is unchanged. */
int reffs_v4_rocksdb_birth_snapshot_check(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_root_inode_no,
	const struct reffs_v4_rocksdb_expected_birth *expected,
	size_t expected_count,
	const struct reffs_v4_rocksdb_birth_slice *observed,
	size_t observed_count, size_t max_records, size_t *checked_count);

#endif
