/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_PROBE_H
#define _REFFS_V4_ROCKSDB_PROBE_H

#include <stdint.h>

#include "reffs/v4_rocksdb_binding.h"
#include "reffs/v4_rocksdb_birth.h"
#include "reffs/v4_rocksdb_birth_index.h"
#include "reffs/v4_rocksdb_birth_counter.h"

/* Candidate names for disposable offline V4 namespace fixtures only. */
#define REFFS_V4_ROCKSDB_NS_FAMILY "v4-namespace-binding-1"
#define REFFS_V4_ROCKSDB_NS_KEY "binding"
#define REFFS_V4_ROCKSDB_SB_FAMILY "v4-superblock-binding-1"
#define REFFS_V4_ROCKSDB_SB_KEY "binding"

/* Open an existing namespace DB with all expected families, with both
 * creation options disabled. Read exactly one raw binding value. Refusal
 * leaves output unchanged. This path-based probe neither pins the caller's
 * state directory nor proves no physical DB-file changes; use only under
 * external quiescence on a disposable copy. It never admits service I/O. */
int reffs_v4_rocksdb_namespace_probe_offline(
	const char *state_dir,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN]);

/* Read one exact candidate reservation value from the existing namespace
 * V4 family. The caller must externally pin that DB and independently
 * validate its namespace binding, index key and returned value. No writer,
 * allocator or admission action is performed. */
int reffs_v4_rocksdb_birth_index_probe_offline(
	const char *state_dir, const uint8_t birth_id[16],
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN]);

/* One-snapshot, bounded scan of the exact candidate namespace V4 family.
 * The expected binding must have independent provenance; the caller must
 * externally hold the DB path and exclude writers. Duplicate allocation
 * serials are refused. A successful scan only
 * publishes decoded structural records, not an issuer or admission proof.
 * Refusal preserves records and count_out. */
int reffs_v4_rocksdb_birth_index_inventory_probe_offline(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records, struct reffs_v4_rocksdb_birth_index *records,
	size_t *count_out);

/* Counter-aware variant: requires exactly one sealed high-water row in the
 * same snapshot as the binding and complete index. Refusal preserves all
 * outputs. Zero with an empty index and UINT64_MAX are valid read-only
 * observations; a future writer must refuse to advance UINT64_MAX. A
 * matching snapshot is structural evidence, not issuer custody. */
int reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records, struct reffs_v4_rocksdb_birth_index *records,
	size_t *count_out, struct reffs_v4_rocksdb_birth_counter *counter_out);

/* Analogous disposable per-SB probe. It does not create sb_<id> or open a
 * service backend. The caller must externally hold the directory and DB
 * identity stable, and validate the returned bytes before any use. */
int reffs_v4_rocksdb_sb_probe_offline(
	const char *backend_path, uint64_t sb_id,
	uint8_t out[REFFS_V4_ROCKSDB_SB_BINDING_LEN]);

/* Read one candidate birth value from the same exact existing per-SB family
 * set. The caller must decode and join it to a separately validated SB and
 * expected inode identity. No production backend or admission is touched. */
int reffs_v4_rocksdb_birth_probe_offline(
	const char *backend_path, uint64_t sb_id, uint64_t inode_no,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN]);

/* Disposable, read-only scan of one existing per-SB DB. Checks the exact
 * family set, held SB binding, every inode key and every candidate birth
 * key from one RocksDB snapshot before calling the pure identity-set check.
 * The caller must externally pin the path and independently establish the
 * expected list and SB UUID independently of the scanned SB record;
 * a successful count does not authorize V4 admission. */
int reffs_v4_rocksdb_birth_inventory_probe_offline(
	const char *backend_path, uint64_t sb_id,
	const uint8_t expected_sb_uuid[16],
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t root_inode_no,
	const struct reffs_v4_rocksdb_expected_birth *expected,
	size_t expected_count, size_t max_records, size_t *checked_count);

#endif
