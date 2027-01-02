/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_RETAINED_GENERATION_CODEC_H
#define _REFFS_NFS4_V4_RETAINED_GENERATION_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_retained_root_codec.h"

/* Provisional immutable object for the separate retained-root manifest. */
#define REFFS_V4_RETAINED_GENERATION_HEADER_LEN 152U
#define REFFS_V4_RETAINED_GENERATION_SEAL_LEN 32U
#define REFFS_V4_RETAINED_GENERATION_MAX_PAYLOAD (4U * 1024U * 1024U)
#define REFFS_V4_RETAINED_GENERATION_MAX_LEN             \
	(REFFS_V4_RETAINED_GENERATION_HEADER_LEN + 64U + \
	 REFFS_V4_RETAINED_GENERATION_MAX_PAYLOAD +      \
	 REFFS_V4_RETAINED_GENERATION_SEAL_LEN)

struct reffs_v4_retained_generation {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint8_t generation_id[16];
	uint8_t predecessor_id[16];
	uint64_t inode_no;
	uint64_t index;
	uint32_t guard_gen;
	uint32_t guard_client;
	uint64_t owner_cohort;
	uint32_t owner_client;
	uint32_t owner_id;
	uint32_t payload_id;
	uint32_t algorithm;
	uint32_t checksum_len;
	uint8_t checksum[64];
	const uint8_t *payload; /* borrowed from encoded bytes on decode */
	uint32_t payload_len;
};

/* Pure offline codec. The checksum covers the assigned guard, owner,
 * payload ID, effective length, and payload in the split CHUNK format.
 * Neither function selects a root, publishes bytes, or admits I/O.
 * Outputs remain unchanged on refusal. */
int reffs_v4_retained_generation_encode(
	const struct reffs_v4_retained_generation *record, uint8_t *bytes,
	size_t capacity, size_t *length);
int reffs_v4_retained_generation_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_retained_generation *result);

enum reffs_v4_retained_generation_role {
	REFFS_V4_RETAINED_VISIBLE,
	REFFS_V4_RETAINED_SUCCESSOR,
	REFFS_V4_RETAINED_PREDECESSOR,
};

/* Join a decoded object to one selected manifest row by exact identity,
 * checksum algorithm, and nominal-stride bound.
 * The caller owns and retains the object bytes and previously validated
 * manifest. The predecessor relationship is not inferred from a role.
 * On refusal, *result is unchanged. */
int reffs_v4_retained_generation_join(
	const struct reffs_v4_retained_manifest *manifest, uint64_t index,
	enum reffs_v4_retained_generation_role role, const uint8_t *bytes,
	size_t length, struct reffs_v4_retained_generation *result);

#endif
