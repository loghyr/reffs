/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V2_REGISTRY_CODEC_H
#define _REFFS_V2_REGISTRY_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/sb_registry.h"

/* Offline candidate only. V1 on-disk entries remain byte-for-byte separate;
 * no production registry writer/loader or V4 admission path selects V2. */
#define REFFS_V2_REGISTRY_VERSION 2U
#define REFFS_V2_REGISTRY_MAX_ENTRIES 4096U
#define REFFS_V2_REGISTRY_HEADER_LEN 24U
#define REFFS_V2_REGISTRY_ENTRY_LEN 4700U
#define REFFS_V2_REGISTRY_REF_LEN 56U
#define REFFS_V2_REGISTRY_SEAL_LEN 32U
#define REFFS_V2_POLICY_EMPTY 0U
#define REFFS_V2_POLICY_SIDECAR 1U

struct reffs_v2_registry_policy_ref {
	uint32_t mode;
	uint32_t sidecar_len;
	uint8_t generation_id[16];
	uint8_t digest[32];
};

/* Explicit fixed-width big-endian V2 fields, with byte-array UUIDs and paths.
 * The seal detects damage, not writer authenticity. V1 disk bytes stay
 * separate. On failure outputs stay untouched; the caller owns publication. */
int reffs_v2_registry_encode(const struct sb_registry_entry *entries,
			     const struct reffs_v2_registry_policy_ref *refs,
			     uint32_t count, uint32_t next_id, uint8_t *out,
			     size_t capacity, size_t *written);
int reffs_v2_registry_decode(const uint8_t *bytes, size_t length,
			     struct sb_registry_entry *entries_out,
			     struct reffs_v2_registry_policy_ref *refs_out,
			     size_t capacity, uint32_t *count_out,
			     uint32_t *next_id_out);

/* Synthetic cold join: verify every referenced immutable policy before
 * publishing the staged entry/reference arrays. No live export is created. */
int reffs_v2_registry_join_policies_at(
	int dirfd, const uint8_t *bytes, size_t length,
	struct sb_registry_entry *entries_out,
	struct reffs_v2_registry_policy_ref *refs_out, size_t capacity,
	uint32_t *count_out, uint32_t *next_id_out);

#endif
