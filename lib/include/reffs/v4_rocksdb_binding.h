/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_BINDING_H
#define _REFFS_V4_ROCKSDB_BINDING_H

#include <stddef.h>
#include <stdint.h>

#define REFFS_V4_ROCKSDB_BINDING_LEN 128U
#define REFFS_V4_ROCKSDB_SB_BINDING_LEN 160U
#define REFFS_V4_ROCKSDB_PREPARING 1U
#define REFFS_V4_ROCKSDB_ENABLED 2U

/* Provisional offline namespace record. This codec neither creates a RocksDB
 * column family nor selects production V4. The IDs are independent of the
 * ordinary V1 RocksDB root UUID, which is regenerated on each start. */
struct reffs_v4_rocksdb_binding {
	uint8_t store_id[16];
	uint8_t state_id[16];
	uint8_t root_sb_id[16];
	uint64_t revision;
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

/* Fixed 128-byte big-endian record. Refusal leaves the output untouched. */
int reffs_v4_rocksdb_binding_encode(
	const struct reffs_v4_rocksdb_binding *record,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN]);
int reffs_v4_rocksdb_binding_decode(
	const uint8_t *bytes, size_t length,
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

#endif
