/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/layout_segment.h"
#include "reffs/super_block.h"
#include "reffs/v2_policy_io.h"
#include "reffs/v2_registry_codec.h"

_Static_assert(REFFS_V2_REGISTRY_ENTRY_LEN ==
		       8 + 4 + 4 + 16 + 4 + 4 + SB_REGISTRY_MAX_FLAVORS * 4 +
			       4 + SB_REGISTRY_MAX_DSTORES * 4 + 4 + 4 + 4 + 2 +
			       2 + SB_REGISTRY_MAX_PATH * 2,
	       "V2 registry entry width");

static void put_u16(uint8_t *out, uint16_t value)
{
	out[0] = value >> 8;
	out[1] = value;
}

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

static uint16_t get_u16(const uint8_t *bytes)
{
	return ((uint16_t)bytes[0] << 8) | bytes[1];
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

static void put_header(uint8_t *out, uint32_t count, uint32_t next_id)
{
	put_u32(out, SB_REGISTRY_MAGIC);
	put_u32(out + 4, REFFS_V2_REGISTRY_VERSION);
	put_u32(out + 8, count);
	put_u32(out + 12, next_id);
	put_u32(out + 16, REFFS_V2_REGISTRY_ENTRY_LEN);
	put_u32(out + 20, REFFS_V2_REGISTRY_REF_LEN);
}

static bool get_header(const uint8_t *bytes, size_t length, uint32_t *count,
		       uint32_t *next_id)
{
	if (length < REFFS_V2_REGISTRY_HEADER_LEN ||
	    get_u32(bytes) != SB_REGISTRY_MAGIC ||
	    get_u32(bytes + 4) != REFFS_V2_REGISTRY_VERSION ||
	    get_u32(bytes + 16) != REFFS_V2_REGISTRY_ENTRY_LEN ||
	    get_u32(bytes + 20) != REFFS_V2_REGISTRY_REF_LEN)
		return false;
	*count = get_u32(bytes + 8);
	*next_id = get_u32(bytes + 12);
	return true;
}

static void put_entry(uint8_t *out, const struct sb_registry_entry *entry)
{
	uint8_t *p = out;

#define PUT32(v)                 \
	do {                     \
		put_u32(p, (v)); \
		p += 4;          \
	} while (0)
	put_u64(p, entry->sre_id);
	p += 8;
	PUT32(entry->sre_state);
	PUT32(entry->sre_storage_type);
	memcpy(p, entry->sre_uuid, 16);
	p += 16;
	PUT32(entry->sre_layout_types);
	PUT32(entry->sre_nflavors);
	for (size_t i = 0; i < SB_REGISTRY_MAX_FLAVORS; i++)
		PUT32(entry->sre_flavors[i]);
	PUT32(entry->sre_ndstores);
	for (size_t i = 0; i < SB_REGISTRY_MAX_DSTORES; i++)
		PUT32(entry->sre_dstore_ids[i]);
	PUT32(entry->sre_stripe_unit);
	PUT32(entry->sre_checksum_algorithm);
	PUT32(entry->sre_default_coding.cs_encoding_type);
	put_u16(p, entry->sre_default_coding.cs_k);
	p += 2;
	put_u16(p, entry->sre_default_coding.cs_m);
	p += 2;
	memcpy(p, entry->sre_path, SB_REGISTRY_MAX_PATH);
	p += SB_REGISTRY_MAX_PATH;
	memcpy(p, entry->sre_backend_path, SB_REGISTRY_MAX_PATH);
#undef PUT32
}

static void get_entry(const uint8_t *bytes, struct sb_registry_entry *entry)
{
	const uint8_t *p = bytes;

#define GET32(v)                  \
	do {                      \
		(v) = get_u32(p); \
		p += 4;           \
	} while (0)
	entry->sre_id = get_u64(p);
	p += 8;
	GET32(entry->sre_state);
	GET32(entry->sre_storage_type);
	memcpy(entry->sre_uuid, p, 16);
	p += 16;
	GET32(entry->sre_layout_types);
	GET32(entry->sre_nflavors);
	for (size_t i = 0; i < SB_REGISTRY_MAX_FLAVORS; i++)
		GET32(entry->sre_flavors[i]);
	GET32(entry->sre_ndstores);
	for (size_t i = 0; i < SB_REGISTRY_MAX_DSTORES; i++)
		GET32(entry->sre_dstore_ids[i]);
	GET32(entry->sre_stripe_unit);
	GET32(entry->sre_checksum_algorithm);
	GET32(entry->sre_default_coding.cs_encoding_type);
	entry->sre_default_coding.cs_k = get_u16(p);
	p += 2;
	entry->sre_default_coding.cs_m = get_u16(p);
	p += 2;
	memcpy(entry->sre_path, p, SB_REGISTRY_MAX_PATH);
	p += SB_REGISTRY_MAX_PATH;
	memcpy(entry->sre_backend_path, p, SB_REGISTRY_MAX_PATH);
#undef GET32
}

static void put_ref(uint8_t *out,
		    const struct reffs_v2_registry_policy_ref *ref)
{
	put_u32(out, ref->mode);
	put_u32(out + 4, ref->sidecar_len);
	memcpy(out + 8, ref->generation_id, 16);
	memcpy(out + 24, ref->digest, 32);
}

static void get_ref(const uint8_t *bytes,
		    struct reffs_v2_registry_policy_ref *ref)
{
	ref->mode = get_u32(bytes);
	ref->sidecar_len = get_u32(bytes + 4);
	memcpy(ref->generation_id, bytes + 8, 16);
	memcpy(ref->digest, bytes + 24, 32);
}

static bool nonzero(const uint8_t *bytes, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= bytes[i];
	return any != 0;
}

static bool all_zero(const uint8_t *bytes, size_t length)
{
	return !nonzero(bytes, length);
}

static bool canonical_path(const char *path, size_t length, bool required)
{
	const char *end = memchr(path, 0, length);

	return end && (!required || end != path) &&
	       all_zero((const uint8_t *)end + 1,
			length - (size_t)(end - path) - 1);
}

static bool entry_valid(const struct sb_registry_entry *entry, uint32_t next_id)
{
	const uint32_t known_layouts = SB_LAYOUT_FILE | SB_LAYOUT_FLEX_FILES |
				       SB_LAYOUT_FLEX_FILES_V2;

	if (entry->sre_nflavors > SB_REGISTRY_MAX_FLAVORS ||
	    entry->sre_ndstores > SB_REGISTRY_MAX_DSTORES)
		return false;
	for (uint32_t i = entry->sre_nflavors; i < SB_REGISTRY_MAX_FLAVORS;
	     i++) {
		if (entry->sre_flavors[i])
			return false;
	}
	for (uint32_t i = entry->sre_ndstores; i < SB_REGISTRY_MAX_DSTORES;
	     i++) {
		if (entry->sre_dstore_ids[i])
			return false;
	}

	return entry->sre_id >= SB_REGISTRY_FIRST_ID &&
	       entry->sre_id < next_id &&
	       nonzero(entry->sre_uuid, sizeof(entry->sre_uuid)) &&
	       entry->sre_state <= SB_UNMOUNTED &&
	       entry->sre_storage_type <= REFFS_STORAGE_ROCKSDB &&
	       canonical_path(entry->sre_path, sizeof(entry->sre_path), true) &&
	       canonical_path(entry->sre_backend_path,
			      sizeof(entry->sre_backend_path), false) &&
	       !(entry->sre_layout_types & ~known_layouts) &&
	       entry->sre_checksum_algorithm <= LAYOUT_CHECKSUM_ALG_BLAKE3 &&
	       super_block_default_coding_valid(&entry->sre_default_coding);
}

static bool ref_valid(const struct reffs_v2_registry_policy_ref *ref,
		      const struct sb_registry_entry *entry)
{
	if (ref->mode == REFFS_V2_POLICY_EMPTY)
		return !entry->sre_nflavors && !ref->sidecar_len &&
		       all_zero(ref->generation_id,
				sizeof(ref->generation_id)) &&
		       all_zero(ref->digest, sizeof(ref->digest));
	if (ref->mode != REFFS_V2_POLICY_SIDECAR)
		return false;
	return ref->sidecar_len >=
		       REFFS_V2_POLICY_HEADER_LEN + REFFS_V2_POLICY_SEAL_LEN &&
	       ref->sidecar_len <= REFFS_V2_POLICY_MAX_LEN &&
	       nonzero(ref->generation_id, sizeof(ref->generation_id)) &&
	       nonzero(ref->digest, sizeof(ref->digest));
}

static int validate_set(const struct sb_registry_entry *entries,
			const struct reffs_v2_registry_policy_ref *refs,
			uint32_t count, uint32_t next_id)
{
	if (count > REFFS_V2_REGISTRY_MAX_ENTRIES ||
	    next_id < SB_REGISTRY_FIRST_ID || (count && (!entries || !refs)))
		return -EINVAL;
	for (uint32_t i = 0; i < count; i++) {
		if (!entry_valid(&entries[i], next_id) ||
		    !ref_valid(&refs[i], &entries[i]))
			return -EBADMSG;
		for (uint32_t j = 0; j < i; j++) {
			if (entries[i].sre_id == entries[j].sre_id ||
			    !memcmp(entries[i].sre_uuid, entries[j].sre_uuid,
				    16))
				return -EBADMSG;
		}
	}
	return 0;
}

static bool record_length(uint32_t count, size_t *length)
{
	size_t each = REFFS_V2_REGISTRY_ENTRY_LEN + REFFS_V2_REGISTRY_REF_LEN;

	if (count > REFFS_V2_REGISTRY_MAX_ENTRIES ||
	    count > (SIZE_MAX - REFFS_V2_REGISTRY_HEADER_LEN -
		     REFFS_V2_REGISTRY_SEAL_LEN) /
			    each)
		return false;
	*length = REFFS_V2_REGISTRY_HEADER_LEN + (size_t)count * each +
		  REFFS_V2_REGISTRY_SEAL_LEN;
	return true;
}

int reffs_v2_registry_encode(const struct sb_registry_entry *entries,
			     const struct reffs_v2_registry_policy_ref *refs,
			     uint32_t count, uint32_t next_id, uint8_t *out,
			     size_t capacity, size_t *written)
{
	uint8_t *staged;
	size_t length, entries_len;
	int ret;

	if (!out || !written || !record_length(count, &length))
		return -EINVAL;
	ret = validate_set(entries, refs, count, next_id);
	if (ret)
		return ret;
	if (capacity < length)
		return -ENOSPC;
	staged = calloc(1, length);
	if (!staged)
		return -ENOMEM;
	entries_len = (size_t)count * REFFS_V2_REGISTRY_ENTRY_LEN;
	put_header(staged, count, next_id);
	if (count) {
		for (uint32_t i = 0; i < count; i++) {
			put_entry(staged + REFFS_V2_REGISTRY_HEADER_LEN +
					  (size_t)i *
						  REFFS_V2_REGISTRY_ENTRY_LEN,
				  &entries[i]);
			put_ref(staged + REFFS_V2_REGISTRY_HEADER_LEN +
					entries_len +
					(size_t)i * REFFS_V2_REGISTRY_REF_LEN,
				&refs[i]);
		}
	}
	ret = SHA256(staged, length - REFFS_V2_REGISTRY_SEAL_LEN,
		     staged + length - REFFS_V2_REGISTRY_SEAL_LEN) ?
		      0 :
		      -EIO;
	if (!ret) {
		memcpy(out, staged, length);
		*written = length;
	}
	free(staged);
	return ret;
}

int reffs_v2_registry_decode(const uint8_t *bytes, size_t length,
			     struct sb_registry_entry *entries_out,
			     struct reffs_v2_registry_policy_ref *refs_out,
			     size_t capacity, uint32_t *count_out,
			     uint32_t *next_id_out)
{
	struct sb_registry_entry *entries = NULL;
	struct reffs_v2_registry_policy_ref *refs = NULL;
	uint32_t count, next_id;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	size_t expected, entries_len;
	int ret;

	if (!bytes || !count_out || !next_id_out ||
	    length < REFFS_V2_REGISTRY_HEADER_LEN + REFFS_V2_REGISTRY_SEAL_LEN)
		return -EINVAL;
	if (!get_header(bytes, length, &count, &next_id) ||
	    !record_length(count, &expected) || expected != length ||
	    count > capacity || (count && (!entries_out || !refs_out)))
		return -EBADMSG;
	if (!SHA256(bytes, length - REFFS_V2_REGISTRY_SEAL_LEN, digest))
		return -EIO;
	if (CRYPTO_memcmp(digest, bytes + length - REFFS_V2_REGISTRY_SEAL_LEN,
			  REFFS_V2_REGISTRY_SEAL_LEN))
		return -EBADMSG;
	if (count) {
		entries = calloc(count, sizeof(*entries));
		refs = calloc(count, sizeof(*refs));
		if (!entries || !refs) {
			ret = -ENOMEM;
			goto out;
		}
	}
	entries_len = (size_t)count * REFFS_V2_REGISTRY_ENTRY_LEN;
	if (count) {
		for (uint32_t i = 0; i < count; i++) {
			get_entry(bytes + REFFS_V2_REGISTRY_HEADER_LEN +
					  (size_t)i *
						  REFFS_V2_REGISTRY_ENTRY_LEN,
				  &entries[i]);
			get_ref(bytes + REFFS_V2_REGISTRY_HEADER_LEN +
					entries_len +
					(size_t)i * REFFS_V2_REGISTRY_REF_LEN,
				&refs[i]);
		}
	}
	ret = validate_set(entries, refs, count, next_id);
	if (ret)
		goto out;
	if (count) {
		memcpy(entries_out, entries, (size_t)count * sizeof(*entries));
		memcpy(refs_out, refs, (size_t)count * sizeof(*refs));
	}
	*count_out = count;
	*next_id_out = next_id;
out:
	free(refs);
	free(entries);
	return ret;
}

static bool union_matches(const struct sb_registry_entry *entry,
			  const struct reffs_v2_policy_record *policy)
{
	uint32_t union_values[SB_REGISTRY_MAX_FLAVORS] = { 0 };
	uint32_t count = 0;

	for (uint32_t i = 0; i < policy->count; i++) {
		const struct reffs_v2_policy_rule *rule = &policy->rules[i];

		for (uint32_t f = 0; f < rule->nflavors; f++) {
			bool seen = false;

			for (uint32_t j = 0; j < count; j++) {
				if (union_values[j] == rule->flavors[f])
					seen = true;
			}
			if (!seen) {
				if (count == SB_REGISTRY_MAX_FLAVORS)
					return false;
				union_values[count++] = rule->flavors[f];
			}
		}
	}
	return entry->sre_nflavors == count &&
	       !memcmp(entry->sre_flavors, union_values,
		       (size_t)count * sizeof(*union_values));
}

int reffs_v2_registry_join_policies_at(
	int dirfd, const uint8_t *bytes, size_t length,
	struct sb_registry_entry *entries_out,
	struct reffs_v2_registry_policy_ref *refs_out, size_t capacity,
	uint32_t *count_out, uint32_t *next_id_out)
{
	struct sb_registry_entry *entries = NULL;
	struct reffs_v2_registry_policy_ref *refs = NULL;
	struct reffs_v2_policy_record policy;
	char name[REFFS_V2_POLICY_NAME_LEN];
	uint32_t count, next_id;
	size_t expected;
	int ret;

	if (dirfd < 0 || !bytes || !count_out || !next_id_out ||
	    length < REFFS_V2_REGISTRY_HEADER_LEN)
		return -EINVAL;
	if (!get_header(bytes, length, &count, &next_id) ||
	    !record_length(count, &expected) || expected != length)
		return -EBADMSG;
	if (count > capacity || (count && (!entries_out || !refs_out)))
		return -ENOSPC;
	if (count) {
		entries = calloc(count, sizeof(*entries));
		refs = calloc(count, sizeof(*refs));
		if (!entries || !refs) {
			ret = -ENOMEM;
			goto out;
		}
	}
	ret = reffs_v2_registry_decode(bytes, length, entries, refs, count,
				       &count, &next_id);
	if (ret)
		goto out;
	for (uint32_t i = 0; i < count; i++) {
		if (refs[i].mode == REFFS_V2_POLICY_EMPTY)
			continue;
		memset(&policy, 0, sizeof(policy));
		policy.sb_id = entries[i].sre_id;
		memcpy(policy.super_id, entries[i].sre_uuid, 16);
		memcpy(policy.generation_id, refs[i].generation_id, 16);
		ret = reffs_v2_policy_name(&policy, name, sizeof(name));
		if (ret)
			goto out;
		ret = reffs_v2_policy_read_at(dirfd, name, entries[i].sre_id,
					      entries[i].sre_uuid,
					      refs[i].generation_id,
					      refs[i].digest, &policy);
		if (ret)
			goto out;
		if (refs[i].sidecar_len !=
			    REFFS_V2_POLICY_HEADER_LEN +
				    policy.count * REFFS_V2_POLICY_RULE_LEN +
				    REFFS_V2_POLICY_SEAL_LEN ||
		    !union_matches(&entries[i], &policy)) {
			ret = -EBADMSG;
			goto out;
		}
	}
	if (count) {
		memcpy(entries_out, entries, (size_t)count * sizeof(*entries));
		memcpy(refs_out, refs, (size_t)count * sizeof(*refs));
	}
	*count_out = count;
	*next_id_out = next_id;
out:
	free(refs);
	free(entries);
	return ret;
}
