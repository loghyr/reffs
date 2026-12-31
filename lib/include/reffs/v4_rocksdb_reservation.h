/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_RESERVATION_H
#define _REFFS_V4_ROCKSDB_RESERVATION_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_rocksdb_birth_index.h"

/* Disposable, offline fixture API only. No service path calls this API.
 * The caller must own the private state directory and exclude actors that
 * do not honor its advisory lock. No V4 admission follows from a reservation. */
struct reffs_v4_rocksdb_reservation_owner;

/* Must be provisioned by the disposable fixture before owner_open. It is
 * an accidental-use guard, not authority against a same-UID adversary. */
#define REFFS_V4_ROCKSDB_DISPOSABLE_MARKER ".reffs-v4-disposable-only"
#define REFFS_V4_ROCKSDB_DISPOSABLE_MARKER_CONTENT \
	"REFFS-V4-DISPOSABLE-OWNER-1\n"

struct reffs_v4_rocksdb_reservation_request {
	uint8_t store_id[16];
	uint8_t sb_uuid[16];
	uint8_t birth_id[16];
	uint64_t sb_id;
	uint64_t inode_no;
};

enum reffs_v4_rocksdb_reservation_test_fault {
	REFFS_V4_ROCKSDB_RESERVE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_RESERVE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_RESERVE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_RESERVE_FAIL_READBACK,
};

/* Requires an existing exact five-family namespace with a sealed binding,
 * initialized high-water counter and complete retained index. Refusal leaves
 * owner_out unchanged. max_records bounds the retained index after reserve. */
int reffs_v4_rocksdb_reservation_owner_open_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records,
	struct reffs_v4_rocksdb_reservation_owner **owner_out);

/* One synchronous namespace batch, followed by close/reopen readback under
 * the held advisory owner. Reserve calls on one owner are serialized; the
 * caller must not close an owner concurrently with reserve. On uncertain
 * I/O, the owner is poisoned. Exact
 * same-UUID/same-tuple RESERVED retry returns the retained serial; conflicting
 * UUID use refuses. Failure leaves result unchanged. Faults are for focused
 * disposable fixture controls, never production admission. */
int reffs_v4_rocksdb_reserve_birth_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_reservation_request *request,
	enum reffs_v4_rocksdb_reservation_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result);

void reffs_v4_rocksdb_reservation_owner_close_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner);

#endif
