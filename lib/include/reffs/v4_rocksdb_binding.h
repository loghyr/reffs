/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_BINDING_H
#define _REFFS_V4_ROCKSDB_BINDING_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_inode_codec.h"

#define REFFS_V4_ROCKSDB_BINDING_LEN 128U
#define REFFS_V4_ROCKSDB_SB_BINDING_LEN 160U
/* The V1 registry loader accepts up to 4096 listed SBs; add the root SB. */
#define REFFS_V4_ROCKSDB_MAX_SUPERBLOCKS 4097U
#define REFFS_V4_ROCKSDB_PREPARING 1U
#define REFFS_V4_ROCKSDB_ENABLED 2U

/* Provisional offline namespace record. This codec neither creates a RocksDB
 * column family nor selects production V4. The IDs are independent of the
 * ordinary V1 RocksDB root UUID, which is regenerated on each start. */
struct reffs_v4_rocksdb_binding {
	uint8_t store_id[16];
	uint8_t state_id[16];
	uint8_t root_sb_id[16];
	uint64_t revision; /* identity-graph revision shared with each SB */
	uint64_t boot_incarnation;
	uint16_t phase;
};

/* Provisional per-superblock metadata record. selected_root_id names the
 * independently validated V4 root for this SB; it is not the ordinary V1
 * per-start root UUID. A codec/join match never admits production I/O. */
struct reffs_v4_rocksdb_sb_binding {
	uint8_t store_id[16];
	uint8_t state_id[16];
	uint8_t sb_uuid[16];
	uint8_t selected_root_id[16];
	uint64_t sb_id;
	uint64_t revision;
};

struct reffs_v4_rocksdb_expected_sb {
	uint64_t sb_id;
	uint8_t sb_uuid[16];
};

struct reffs_v4_rocksdb_record_slice {
	const uint8_t *bytes;
	size_t length;
};

/* Fixed 128-byte big-endian record. Refusal leaves the output untouched. */
int reffs_v4_rocksdb_binding_encode(
	const struct reffs_v4_rocksdb_binding *record,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN]);
int reffs_v4_rocksdb_binding_decode(const uint8_t *bytes, size_t length,
				    struct reffs_v4_rocksdb_binding *record);

int reffs_v4_rocksdb_sb_binding_encode(
	const struct reffs_v4_rocksdb_sb_binding *record,
	uint8_t out[REFFS_V4_ROCKSDB_SB_BINDING_LEN]);
int reffs_v4_rocksdb_sb_binding_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_sb_binding *record);
/* Checks identity fields against the namespace and a caller-validated SB
 * registry entry, including the special durable root-SB UUID. This does not
 * establish that any record or registry entry was durably published. */
int reffs_v4_rocksdb_sb_binding_join(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16]);

/* Bounded, order-independent comparison of decoded records to the caller's
 * selected registry set. The registry and records must be independently
 * validated and held stable by the caller; a match does not admit I/O. */
int reffs_v4_rocksdb_sb_binding_set_check(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *records, size_t record_count,
	const struct reffs_v4_rocksdb_expected_sb *expected,
	size_t expected_count);

/* Decode and join one caller-held byte snapshot. No RocksDB open or lifetime
 * pin is performed. A successful decoded result is not service admission. */
int reffs_v4_rocksdb_snapshot_validate(
	const uint8_t *namespace_bytes, size_t namespace_length,
	const struct reffs_v4_rocksdb_record_slice *sb_bytes, size_t sb_count,
	const struct reffs_v4_rocksdb_expected_sb *expected,
	size_t expected_count, struct reffs_v4_rocksdb_binding *result);

/* Identity-only join for one decoded V4 regular-file inode. The expected
 * birth UUID must come from an independently checked authority, such as a
 * future versioned filehandle. No database value or handle is selected here. */
int reffs_v4_rocksdb_inode_identity_check(
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t expected_sb_id, const uint8_t expected_sb_uuid[16],
	uint64_t expected_inode_no, const uint8_t expected_file_id[16],
	const struct reffs_v4_inode_record *inode);

#endif
