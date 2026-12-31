/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_BIRTH_H
#define _REFFS_V4_ROCKSDB_BIRTH_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_rocksdb_binding.h"

#define REFFS_V4_ROCKSDB_BIRTH_LEN 128U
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

/* Refusal leaves output unchanged. A successful identity join is not I/O
 * admission and does not prove that a DB record was durably published. */
int reffs_v4_rocksdb_birth_encode(const struct reffs_v4_rocksdb_birth *record,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN]);
int reffs_v4_rocksdb_birth_decode(const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_birth *record);
int reffs_v4_rocksdb_birth_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_birth_id[16],
	const struct reffs_v4_rocksdb_birth *birth);

#endif
