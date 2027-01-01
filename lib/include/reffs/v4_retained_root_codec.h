/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_RETAINED_ROOT_CODEC_H
#define _REFFS_V4_RETAINED_ROOT_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_inode_codec.h"

/* Separate provisional format. No production backend selects these bytes. */
#define REFFS_V4_RETAINED_MAX_ROWS 1048576U
#define REFFS_V4_RETAINED_MANIFEST_HEADER 124U
#define REFFS_V4_RETAINED_MANIFEST_ROW 72U
#define REFFS_V4_RETAINED_MANIFEST_SEAL 32U
#define REFFS_V4_RETAINED_CURRENT_LEN 128U
#define REFFS_V4_RETAINED_MAX_LEN                                      \
	(REFFS_V4_RETAINED_MANIFEST_HEADER +                           \
	 REFFS_V4_RETAINED_MAX_ROWS * REFFS_V4_RETAINED_MANIFEST_ROW + \
	 REFFS_V4_RETAINED_MANIFEST_SEAL)

struct reffs_v4_retained_row {
	uint64_t index;
	uint8_t visible_id[16];
	uint8_t successor_id[16];
	uint8_t predecessor_id[16];
	uint32_t guard_generation;
	uint32_t guard_writer;
	uint8_t guard_never_written;
	uint8_t successor_phase;
	uint8_t visible_phase;
	uint32_t flags;
};

struct reffs_v4_retained_manifest {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint8_t manifest_id[16];
	uint64_t inode_no;
	uint64_t sequence;
	uint32_t nominal_stride;
	uint32_t checksum_algorithm;
	uint64_t high_water;
	uint32_t count;
	struct reffs_v4_retained_row rows[];
};

struct reffs_v4_retained_current {
	uint8_t store_id[16];
	uint8_t file_id[16];
	uint8_t manifest_id[16];
	uint64_t sequence;
	uint8_t manifest_digest[32];
};

/* Pure syntax codecs. Decode bounds allocation by the caller's max_rows;
 * all outputs remain unchanged on refusal. These do not join referenced
 * objects or establish admission, durability, or repair authority. */
int reffs_v4_retained_manifest_encode(
	const struct reffs_v4_retained_manifest *manifest, uint8_t *bytes,
	size_t capacity, size_t *length);
int reffs_v4_retained_manifest_decode(
	const uint8_t *bytes, size_t length, uint32_t max_rows,
	struct reffs_v4_retained_manifest **result);
void reffs_v4_retained_manifest_free(
	struct reffs_v4_retained_manifest *manifest);

int reffs_v4_retained_current_encode(
	const struct reffs_v4_retained_current *current,
	uint8_t bytes[REFFS_V4_RETAINED_CURRENT_LEN]);
int reffs_v4_retained_current_decode(const uint8_t *bytes, size_t length,
				     struct reffs_v4_retained_current *current);

/* Offline binding check for a separately validated inode record. Decode both
 * exact byte strings, then join the selected manifest to the inode and
 * CURRENT identities and digest. This does not validate referenced objects
 * or admit an inode for production I/O. *result is unchanged on refusal. */
int reffs_v4_retained_root_join(const struct reffs_v4_inode_record *inode,
				const uint8_t *current_bytes,
				size_t current_length,
				const uint8_t *manifest_bytes,
				size_t manifest_length, uint32_t max_rows,
				struct reffs_v4_retained_manifest **result);

/* Pure successor-selector plan for a separately prepared manifest. The old
 * CURRENT/manifest pair must join an ENABLED inode. The new manifest must
 * keep the file identity and geometry, advance the sequence by exactly one,
 * use a fresh manifest ID, and preserve high-water. On failure, out is
 * unchanged. This does not inspect referenced generation objects, authorize
 * row transitions, or publish bytes; those are separate caller obligations. */
int reffs_v4_retained_successor_current_plan(
	const struct reffs_v4_inode_record *inode,
	const uint8_t *old_current, size_t old_current_len,
	const uint8_t *old_manifest, size_t old_manifest_len,
	const uint8_t *successor_manifest, size_t successor_manifest_len,
	uint32_t max_rows, uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Offline WRITE-overlay check for two fully allocated manifests. The caller
 * supplies the exact, strictly increasing set of changed chunk indices.
 * Every listed row must select a generation ID absent from its prior row;
 * every other row must be identical. Rows may be added but not removed.
 * The new high-water is exactly the larger of the old high-water and the
 * final changed index plus one. These checks do not prove global ID freshness.
 * This checks no per-row lifecycle transition, referenced object, authority,
 * publication or durability property. It publishes no output. */
int reffs_v4_retained_write_delta_validate(
	const struct reffs_v4_retained_manifest *prior,
	const struct reffs_v4_retained_manifest *next,
	const uint64_t *changed_indices, uint32_t changed_count);

enum reffs_v4_retained_lifecycle_step {
	REFFS_V4_RETAINED_FINALIZE,
	REFFS_V4_RETAINED_COMMIT,
};

/* Pure exact-row PENDING -> FINALIZED or FINALIZED -> COMMITTED plan.
 * COMMIT retains the old visible ID as predecessor and refuses an older
 * predecessor that this one-slot format cannot safely keep. No owner,
 * referenced-object, authorization or wire validation is implied. */
int reffs_v4_retained_lifecycle_delta_validate(
	const struct reffs_v4_retained_manifest *prior,
	const struct reffs_v4_retained_manifest *next,
	enum reffs_v4_retained_lifecycle_step step,
	const uint64_t *changed_indices, uint32_t changed_count);

/* Compose the sealed successor-CURRENT plan with the exact WRITE row delta.
 * Both checks use the same decoded manifests before publishing out; this is
 * an offline planner, not a file publisher or a
 * lifecycle/authority validator. On refusal out remains unchanged. */
int reffs_v4_retained_write_current_plan(
	const struct reffs_v4_inode_record *inode,
	const uint8_t *old_current, size_t old_current_len,
	const uint8_t *old_manifest, size_t old_manifest_len,
	const uint8_t *successor_manifest, size_t successor_manifest_len,
	uint32_t max_rows, const uint64_t *changed_indices,
	uint32_t changed_count,
	uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN]);

/* Compose the sealed successor-CURRENT plan and exact lifecycle row delta;
 * refusal leaves out unchanged. Caller separately verifies referenced
 * generation objects and authorization before any selector publication. */
int reffs_v4_retained_lifecycle_current_plan(
	const struct reffs_v4_inode_record *inode, const uint8_t *old_current,
	size_t old_current_len, const uint8_t *old_manifest,
	size_t old_manifest_len, const uint8_t *successor_manifest,
	size_t successor_manifest_len, uint32_t max_rows,
	enum reffs_v4_retained_lifecycle_step step,
	const uint64_t *changed_indices, uint32_t changed_count,
	uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN]);

#endif
