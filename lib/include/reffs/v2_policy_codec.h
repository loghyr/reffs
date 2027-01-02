/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V2_POLICY_CODEC_H
#define _REFFS_V2_POLICY_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/sb_registry.h"
#include "reffs/settings.h"

/* Offline candidate for an immutable V2 registry policy sidecar. No
 * production registry writer, loader or V4 admission path selects it. */
#define REFFS_V2_POLICY_HEADER_LEN 56U
#define REFFS_V2_POLICY_RULE_LEN 168U
#define REFFS_V2_POLICY_SEAL_LEN 32U
#define REFFS_V2_POLICY_MAX_LEN                           \
	(REFFS_V2_POLICY_HEADER_LEN +                     \
	 SB_MAX_CLIENT_RULES * REFFS_V2_POLICY_RULE_LEN + \
	 REFFS_V2_POLICY_SEAL_LEN)

struct reffs_v2_policy_rule {
	char match[SB_CLIENT_MATCH_MAX];
	uint32_t flags; /* SRCR_* only */
	uint32_t nflavors;
	uint32_t flavors[SB_REGISTRY_MAX_FLAVORS];
};

struct reffs_v2_policy_record {
	uint64_t sb_id;
	uint8_t super_id[16];
	uint8_t generation_id[16];
	uint32_t count;
	struct reffs_v2_policy_rule rules[SB_MAX_CLIENT_RULES];
};

/* Big-endian, exact-length, SHA-256 sealed syntax. The seal detects damage;
 * it does not authenticate the writer. On failure, outputs are unchanged. */
int reffs_v2_policy_encode(const struct reffs_v2_policy_record *record,
			   uint8_t *out, size_t capacity, size_t *written);
int reffs_v2_policy_decode(const uint8_t *bytes, size_t length,
			   uint64_t expected_sb_id,
			   const uint8_t expected_super_id[16],
			   struct reffs_v2_policy_record *record);

#endif
