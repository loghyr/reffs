/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_RESERVATION_H
#define _REFFS_V4_ROCKSDB_RESERVATION_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_rocksdb_birth_index.h"
#include "reffs/v4_rocksdb_edge.h"
#include "reffs/v4_rocksdb_directory_inode.h"
#include "reffs/v4_inode_codec.h"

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

/* Cold-open one exact disposable identity when the last phase write was
 * uncertain. The caller supplies its independent PREPARING binding, including
 * graph revision and boot incarnation. Only phase may differ on disk. The
 * private owner lock is held before reading that phase; the exact namespace
 * inventory must pass before either output changes. No transition follows. */
int reffs_v4_rocksdb_reservation_owner_open_phase_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_preparing,
	size_t max_records,
	struct reffs_v4_rocksdb_reservation_owner **owner_out,
	uint16_t *observed_phase);

/* Cold reopen of the fixed disposable root/directory/file graph. Publish
 * the phase and owner only after the exact namespace and per-SB inventories
 * agree. A PREPARING phase remains non-admissible; this is not a service
 * opener or an external old-reader exclusion proof. */
int reffs_v4_rocksdb_store_reopen_nested_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_preparing,
	size_t max_records,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_root,
	const struct reffs_v4_rocksdb_edge_member *root_to_directory,
	const struct reffs_v4_rocksdb_edge_member *directory_to_file,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_rocksdb_reservation_owner **owner_out,
	uint16_t *observed_phase,
	struct reffs_v4_rocksdb_directory_inode *directory_result,
	struct reffs_v4_inode_record *file_result);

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

enum reffs_v4_rocksdb_prepare_test_fault {
	REFFS_V4_ROCKSDB_PREPARE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_PREPARE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_PREPARE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_PREPARE_FAIL_READBACK,
};

/* Disposable, offline new-file preparation under the selected root only.
 * A PUBLISHED parent index and ENABLED parent sidecar, a RESERVED child
 * index, and an exact SB
 * binding are required. The child inode, PREPARING sidecar and PREPARING
 * edge enter one synchronous per-SB batch. The namespace index is not
 * advanced. No V1 callback or production service invokes this operation.
 * Failure preserves result and poisons the owner after uncertain I/O. */
int reffs_v4_rocksdb_prepare_child_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *expected_child,
	const struct reffs_v4_inode_record *child_inode,
	const struct reffs_v4_rocksdb_edge *edge,
	enum reffs_v4_rocksdb_prepare_test_fault fault,
	struct reffs_v4_rocksdb_birth *result);

/* Read-only cold inventory of the narrowly disposable selected root and one
 * PREPARING regular-file child. Requires all seven per-SB families to have
 * exactly the expected rows; no graph beyond this one edge is accepted.
 * The caller's expected edge and sealed root inode bytes are independent of
 * the DB observation. Staged
 * result is published only after iterator errors and namespace recheck. */
enum reffs_v4_rocksdb_child_inventory_state {
	REFFS_V4_ROCKSDB_CHILD_PREPARED = 0,
	REFFS_V4_ROCKSDB_CHILD_SB_ENABLED,
	REFFS_V4_ROCKSDB_CHILD_PUBLISHED,
};

int reffs_v4_rocksdb_one_child_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *expected_child,
	const struct reffs_v4_rocksdb_edge *expected_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_child_inventory_state state,
	struct reffs_v4_inode_record *result);

/* Classify one retained child without accepting the observed phases as
 * caller expectations. The caller supplies the RESERVED child and PREPARING
 * edge identities; a complete cold inventory must agree before publication.
 * This does not advance or clear any state. */
int reffs_v4_rocksdb_classify_child_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *reserved_child,
	const struct reffs_v4_rocksdb_edge *preparing_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_child_inventory_state *state,
	struct reffs_v4_inode_record *inode);

/* Read-only exact inventory for the selected root and 1..64 regular-file
 * children. The independently supplied members and root bytes must be from
 * outside the observed snapshot. This proves only a flat selected-root
 * fixture, not a directory graph or service admission. Refusal preserves all
 * result elements. The owner is poisoned on a failed cold inventory. */
int reffs_v4_rocksdb_root_sibling_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_edge_member *members,
	size_t member_count,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_inode_record *result);

/* Exact disposable three-node graph: selected root -> non-root directory ->
 * regular file. A V2 root must have nlink 3 and the sole child directory
 * nlink 2; its root birth sidecar must match its revision. The two edge
 * members have independent caller provenance. Refusal preserves both
 * outputs; no writer or service selects this shape. */
int reffs_v4_rocksdb_nested_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_root,
	const struct reffs_v4_rocksdb_edge_member *root_to_directory,
	const struct reffs_v4_rocksdb_edge_member *directory_to_file,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_rocksdb_directory_inode *directory_result,
	struct reffs_v4_inode_record *file_result);

/* Read-only exact prewrite gate for a third RESERVED regular-file birth.
 * The per-SB snapshot must contain only the V2 root and its PUBLISHED
 * directory; the expected directory record comes from outside the scan.
 * A refusal leaves result unchanged. This does not write or admit a file. */
int reffs_v4_rocksdb_nested_file_prewrite_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	struct reffs_v4_rocksdb_directory_inode *result);

enum reffs_v4_rocksdb_nested_file_prepare_fault {
	REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_READBACK,
};

/* Disposable first file-under-directory cut only. With an exact prewrite
 * graph, write the PREPARING file inode/birth/edge in one synchronous per-SB
 * batch; leave its namespace birth RESERVED. A cold exact nested inventory
 * precedes result publication. An uncertain write poisons the owner. */
int reffs_v4_rocksdb_nested_file_prepare_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *file_inode,
	const struct reffs_v4_rocksdb_edge *file_edge,
	enum reffs_v4_rocksdb_nested_file_prepare_fault fault,
	struct reffs_v4_rocksdb_birth *result);

enum reffs_v4_rocksdb_nested_file_enable_fault {
	REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_READBACK,
};

/* Disposable second file-under-directory cut only. From an exact prepared
 * three-node graph, advance the file inode/birth/edge together in one sync
 * per-SB batch. The namespace file birth remains RESERVED. */
int reffs_v4_rocksdb_nested_file_enable_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *prepared_file,
	const struct reffs_v4_rocksdb_edge *prepared_edge,
	enum reffs_v4_rocksdb_nested_file_enable_fault fault,
	struct reffs_v4_rocksdb_birth *result);

enum reffs_v4_rocksdb_nested_file_publish_fault {
	REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_READBACK,
};

/* Disposable final file-under-directory cut only. After an exact cold
 * ENABLED per-SB graph, advance only the file's namespace birth to
 * PUBLISHED. No service path or automatic recovery calls this API. */
int reffs_v4_rocksdb_nested_file_publish_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *enabled_file,
	const struct reffs_v4_rocksdb_edge *enabled_edge,
	enum reffs_v4_rocksdb_nested_file_publish_fault fault,
	struct reffs_v4_rocksdb_birth_index *result);

enum reffs_v4_rocksdb_nested_file_cold_state {
	REFFS_V4_ROCKSDB_NESTED_FILE_COLD_EMPTY = 0,
	REFFS_V4_ROCKSDB_NESTED_FILE_COLD_PREPARED,
	REFFS_V4_ROCKSDB_NESTED_FILE_COLD_SB_ENABLED,
	REFFS_V4_ROCKSDB_NESTED_FILE_COLD_PUBLISHED,
};

/* Read-only exact classification after a cold reopen. This does not resume
 * an interrupted transition, admit V4 I/O, or publish a result on refusal. */
int reffs_v4_rocksdb_nested_file_classify_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *prepared_file,
	const struct reffs_v4_rocksdb_edge *preparing_edge,
	enum reffs_v4_rocksdb_nested_file_cold_state *state);

enum reffs_v4_rocksdb_store_enable_fault {
	REFFS_V4_ROCKSDB_STORE_ENABLE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_READBACK,
};

/* Disposable-only transition from PREPARING to ENABLED after an exact
 * published three-node inventory. The shared namespace/SB graph revision
 * remains 1; phase is the only binding field changed. The namespace binding is
 * the only record written. A failed result poisons the owner and requires
 * cold adjudication. ENABLED here is not production I/O admission. */
int reffs_v4_rocksdb_store_enable_nested_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *published_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_edge *file_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const struct reffs_v4_inode_record *expected_file,
	const uint8_t *root_bytes, size_t root_len,
	enum reffs_v4_rocksdb_store_enable_fault fault,
	struct reffs_v4_rocksdb_binding *result);

/* Compatibility wrapper for the existing two-child fixture. */
int reffs_v4_rocksdb_two_child_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_edge_member members[2],
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_inode_record result[2]);

enum reffs_v4_rocksdb_publish_test_fault {
	REFFS_V4_ROCKSDB_PUBLISH_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_PUBLISH_FAIL_BEFORE_SB,
	REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_SB,
	REFFS_V4_ROCKSDB_PUBLISH_FAIL_SB_READBACK,
	REFFS_V4_ROCKSDB_PUBLISH_FAIL_BEFORE_NS,
	REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_NS,
	REFFS_V4_ROCKSDB_PUBLISH_FAIL_NS_READBACK,
};

/* Disposable explicit two-store transition only. Requires a complete exact
 * PREPARED fixture, changes child inode/sidecar/edge to ENABLED in one sync
 * per-SB batch, cold-checks RESERVED/ENABLED, then changes only the namespace
 * child index to PUBLISHED in a second sync batch and cold-checks again.
 * The namespace binding stays PREPARING; this is not service admission.
 * On uncertainty the owner is poisoned and no implicit retry is attempted. */
int reffs_v4_rocksdb_publish_child_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *expected_child,
	const struct reffs_v4_inode_record *expected_inode,
	const struct reffs_v4_rocksdb_edge *expected_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_publish_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result);

/* One selected-root directory child, in a disposable PREPARING namespace.
 * The caller has already reserved its birth. All three per-SB values enter
 * PREPARING together, then ENABLED together; only then is the namespace
 * birth advanced to PUBLISHED. Each cut is cold-checked. No V1 or service
 * path calls this API. Parent link-count/changeid mutation is not modeled;
 * these bytes cannot be selected as a production namespace. Faults are
 * test-only and never authorize replay. */
enum reffs_v4_rocksdb_directory_publish_test_fault {
	REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_BEFORE_PREPARE,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_PREPARE,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_PREPARE_READBACK,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_ENABLE,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_ENABLE_READBACK,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_BEFORE_NS,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_NS,
	REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_NS_READBACK,
};

int reffs_v4_rocksdb_publish_directory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_root,
	const struct reffs_v4_rocksdb_birth_index *reserved_directory,
	const struct reffs_v4_rocksdb_directory_inode *prepared_directory,
	const struct reffs_v4_rocksdb_edge *prepared_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_directory_publish_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result);

/* Read-only exact prewrite gate for a V2 selected root and one reserved
 * directory birth. Refusal after storage access poisons this owner. */
int reffs_v4_rocksdb_directory_v2_prewrite_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const uint8_t *root_bytes, size_t root_len);

enum reffs_v4_rocksdb_directory_v2_prepare_fault {
	REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_READBACK,
};

/* Disposable PREPARING child triple only. The selected V2 root and its
 * sidecar remain unchanged; no ENABLED or namespace publication follows. */
int reffs_v4_rocksdb_directory_v2_prepare_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *edge,
	const uint8_t *root_bytes, size_t root_len,
	enum reffs_v4_rocksdb_directory_v2_prepare_fault fault);

enum reffs_v4_rocksdb_directory_v2_enable_fault {
	REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_READBACK,
};

/* Per-SB ENABLED batch only. Child birth remains namespace RESERVED. */
int reffs_v4_rocksdb_directory_v2_enable_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *edge,
	const uint8_t *root_before_bytes, size_t root_before_len,
	const uint8_t *root_after_bytes, size_t root_after_len,
	enum reffs_v4_rocksdb_directory_v2_enable_fault fault);

enum reffs_v4_rocksdb_directory_v2_publish_fault {
	REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_NO_FAULT = 0,
	REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_BEFORE_WRITE,
	REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_AFTER_WRITE,
	REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_READBACK,
};

/* Last disposable cut: publish only the namespace child birth after a
 * cold-verified V2 root and ENABLED per-SB directory. */
int reffs_v4_rocksdb_directory_v2_publish_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *enabled,
	const struct reffs_v4_rocksdb_edge *enabled_edge,
	const uint8_t *root_bytes, size_t root_len,
	enum reffs_v4_rocksdb_directory_v2_publish_fault fault,
	struct reffs_v4_rocksdb_birth_index *result);

enum reffs_v4_rocksdb_directory_v2_cold_state {
	REFFS_V4_ROCKSDB_DIR_V2_COLD_EMPTY = 0,
	REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED,
	REFFS_V4_ROCKSDB_DIR_V2_COLD_SB_ENABLED,
	REFFS_V4_ROCKSDB_DIR_V2_COLD_PUBLISHED,
};

/* Classify exact disposable cut states after reopen. No transition or
 * recovery action follows from a successful classification. */
int reffs_v4_rocksdb_directory_v2_classify_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *reserved_child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *preparing_edge,
	const uint8_t *root_before_bytes, size_t root_before_len,
	const uint8_t *root_after_bytes, size_t root_after_len,
	enum reffs_v4_rocksdb_directory_v2_cold_state *state);

/* Exact two-node cold read under the disposable owner. The expected phase
 * is caller supplied, and no transition or admission follows from success. */
int reffs_v4_rocksdb_one_directory_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_root,
	const struct reffs_v4_rocksdb_birth_index *expected_directory,
	const struct reffs_v4_rocksdb_edge *expected_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_child_inventory_state state,
	struct reffs_v4_rocksdb_directory_inode *result);

#endif
