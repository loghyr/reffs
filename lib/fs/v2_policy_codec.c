/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v2_policy_codec.h"

#define POLICY_MAGIC 0x52504c32U /* RPL2 */
#define POLICY_VERSION 2U
#define POLICY_FLAGS (SRCR_RW | SRCR_ROOT_SQUASH | SRCR_ALL_SQUASH)

_Static_assert(SB_CLIENT_MATCH_MAX == 128, "V2 rule match width");
_Static_assert(SB_REGISTRY_MAX_FLAVORS == 8, "V2 rule flavor width");
_Static_assert(REFFS_V2_POLICY_RULE_LEN ==
		       SB_CLIENT_MATCH_MAX + 8 + SB_REGISTRY_MAX_FLAVORS * 4,
	       "V2 rule length");

static void put_u32(uint8_t *out, uint32_t value)
{
	out[0] = value >> 24;
	out[1] = value >> 16;
	out[2] = value >> 8;
	out[3] = value;
}

static void put_u64(uint8_t *out, uint64_t value)
{
	put_u32(out, value >> 32);
	put_u32(out + 4, value);
}

static uint32_t get_u32(const uint8_t *bytes)
{
	return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
	       ((uint32_t)bytes[2] << 8) | bytes[3];
}

static uint64_t get_u64(const uint8_t *bytes)
{
	return ((uint64_t)get_u32(bytes) << 32) | get_u32(bytes + 4);
}

static bool nonzero(const uint8_t *bytes, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= bytes[i];
	return any != 0;
}

static bool flavor_valid(uint32_t flavor)
{
	switch (flavor) {
	case REFFS_AUTH_SYS:
	case REFFS_AUTH_KRB5:
	case REFFS_AUTH_KRB5I:
	case REFFS_AUTH_KRB5P:
	case REFFS_AUTH_TLS:
		return true;
	default:
		return false;
	}
}

static bool rule_valid(const struct reffs_v2_policy_rule *rule)
{
	size_t match_len;

	if (!rule || rule->flags & ~POLICY_FLAGS ||
	    rule->nflavors > SB_REGISTRY_MAX_FLAVORS)
		return false;
	match_len = strnlen(rule->match, sizeof(rule->match));
	if (!match_len || match_len == sizeof(rule->match))
		return false;
	for (size_t i = match_len + 1; i < sizeof(rule->match); i++) {
		if (rule->match[i])
			return false;
	}
	for (uint32_t i = 0; i < rule->nflavors; i++) {
		if (!flavor_valid(rule->flavors[i]))
			return false;
	}
	for (uint32_t i = rule->nflavors; i < SB_REGISTRY_MAX_FLAVORS; i++) {
		if (rule->flavors[i])
			return false;
	}
	return true;
}

int reffs_v2_policy_encode(const struct reffs_v2_policy_record *record,
			   uint8_t *out, size_t capacity, size_t *written)
{
	uint8_t staged[REFFS_V2_POLICY_MAX_LEN] = { 0 };
	size_t length;

	if (!record || !out || !written ||
	    record->sb_id < SB_REGISTRY_FIRST_ID ||
	    !nonzero(record->super_id, sizeof(record->super_id)) ||
	    !nonzero(record->generation_id, sizeof(record->generation_id)) ||
	    record->count > SB_MAX_CLIENT_RULES)
		return -EINVAL;
	length = REFFS_V2_POLICY_HEADER_LEN +
		 (size_t)record->count * REFFS_V2_POLICY_RULE_LEN +
		 REFFS_V2_POLICY_SEAL_LEN;
	if (capacity < length)
		return -ENOSPC;
	put_u32(staged, POLICY_MAGIC);
	put_u32(staged + 4, POLICY_VERSION);
	put_u32(staged + 8, length);
	put_u32(staged + 12, record->count);
	put_u64(staged + 16, record->sb_id);
	memcpy(staged + 24, record->super_id, 16);
	memcpy(staged + 40, record->generation_id, 16);
	for (uint32_t i = 0; i < record->count; i++) {
		const struct reffs_v2_policy_rule *rule = &record->rules[i];
		uint8_t *row = staged + REFFS_V2_POLICY_HEADER_LEN +
			       (size_t)i * REFFS_V2_POLICY_RULE_LEN;

		if (!rule_valid(rule))
			return -EINVAL;
		memcpy(row, rule->match, strlen(rule->match));
		put_u32(row + 128, rule->flags);
		put_u32(row + 132, rule->nflavors);
		for (uint32_t f = 0; f < rule->nflavors; f++)
			put_u32(row + 136 + f * 4, rule->flavors[f]);
	}
	if (!SHA256(staged, length - REFFS_V2_POLICY_SEAL_LEN,
		    staged + length - REFFS_V2_POLICY_SEAL_LEN))
		return -EIO;
	memcpy(out, staged, length);
	*written = length;
	return 0;
}

int reffs_v2_policy_decode(const uint8_t *bytes, size_t length,
			   uint64_t expected_sb_id,
			   const uint8_t expected_super_id[16],
			   struct reffs_v2_policy_record *record)
{
	struct reffs_v2_policy_record staged = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint32_t count;

	if (!bytes || !expected_super_id || !record ||
	    expected_sb_id < SB_REGISTRY_FIRST_ID ||
	    !nonzero(expected_super_id, 16) ||
	    length < REFFS_V2_POLICY_HEADER_LEN + REFFS_V2_POLICY_SEAL_LEN ||
	    length > REFFS_V2_POLICY_MAX_LEN)
		return -EINVAL;
	count = get_u32(bytes + 12);
	if (get_u32(bytes) != POLICY_MAGIC ||
	    get_u32(bytes + 4) != POLICY_VERSION ||
	    get_u32(bytes + 8) != length || count > SB_MAX_CLIENT_RULES ||
	    length != REFFS_V2_POLICY_HEADER_LEN +
			      (size_t)count * REFFS_V2_POLICY_RULE_LEN +
			      REFFS_V2_POLICY_SEAL_LEN ||
	    get_u64(bytes + 16) != expected_sb_id ||
	    memcmp(bytes + 24, expected_super_id, 16) ||
	    !nonzero(bytes + 40, 16))
		return -EBADMSG;
	if (!SHA256(bytes, length - REFFS_V2_POLICY_SEAL_LEN, digest))
		return -EIO;
	if (CRYPTO_memcmp(digest, bytes + length - REFFS_V2_POLICY_SEAL_LEN,
			  REFFS_V2_POLICY_SEAL_LEN))
		return -EBADMSG;
	staged.sb_id = expected_sb_id;
	memcpy(staged.super_id, expected_super_id, 16);
	memcpy(staged.generation_id, bytes + 40, 16);
	staged.count = count;
	for (uint32_t i = 0; i < count; i++) {
		struct reffs_v2_policy_rule *rule = &staged.rules[i];
		const uint8_t *row = bytes + REFFS_V2_POLICY_HEADER_LEN +
				     (size_t)i * REFFS_V2_POLICY_RULE_LEN;
		const uint8_t *end = memchr(row, 0, SB_CLIENT_MATCH_MAX);

		if (!end || end == row)
			return -EBADMSG;
		/* Require canonical zero padding after the first NUL. */
		for (const uint8_t *p = end + 1; p < row + SB_CLIENT_MATCH_MAX;
		     p++) {
			if (*p)
				return -EBADMSG;
		}
		memcpy(rule->match, row, SB_CLIENT_MATCH_MAX);
		rule->flags = get_u32(row + 128);
		rule->nflavors = get_u32(row + 132);
		if (rule->nflavors > SB_REGISTRY_MAX_FLAVORS)
			return -EBADMSG;
		for (uint32_t f = 0; f < SB_REGISTRY_MAX_FLAVORS; f++) {
			uint32_t flavor = get_u32(row + 136 + f * 4);

			if (f < rule->nflavors)
				rule->flavors[f] = flavor;
			else if (flavor)
				return -EBADMSG;
		}
		if (!rule_valid(rule))
			return -EBADMSG;
	}
	*record = staged;
	return 0;
}
