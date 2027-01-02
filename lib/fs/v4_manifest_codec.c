/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_manifest_codec.h"

static const uint8_t manifest_magic[8] = { 'F', 'F', 'V', '2',
					   'M', 'N', 'F', '4' };

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t v = 0;
	for (unsigned i = 0; i < 4; i++)
		v = (v << 8) | p[i];
	return v;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t v = 0;
	for (unsigned i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = (uint8_t)(value >> (24 - 8 * i));
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = (uint8_t)(value >> (56 - 8 * i));
}

static bool nonzero(const uint8_t *p, size_t n)
{
	uint8_t any = 0;
	for (size_t i = 0; i < n; i++)
		any |= p[i];
	return any != 0;
}

static bool reference_valid(const struct reffs_v4_manifest_ref *ref)
{
	bool has_digest = nonzero(ref->digest, sizeof(ref->digest));
	return ref->generation_id ? has_digest : !has_digest;
}

static bool reference_empty(const struct reffs_v4_manifest_ref *ref)
{
	return ref->generation_id == 0;
}

static void parse_ref(struct reffs_v4_manifest_ref *ref, const uint8_t *p)
{
	ref->generation_id = get_u64(p);
	memcpy(ref->digest, p + 8, sizeof(ref->digest));
}

static void encode_ref(uint8_t *p, const struct reffs_v4_manifest_ref *ref)
{
	put_u64(p, ref->generation_id);
	memcpy(p + 8, ref->digest, sizeof(ref->digest));
}

int reffs_v4_manifest_encode(const struct reffs_v4_manifest *manifest,
			     uint8_t *bytes, size_t capacity, size_t *length)
{
	uint8_t *staged;
	uint64_t previous = 0;
	size_t size;

	if (!manifest || !bytes || !length ||
	    !nonzero(manifest->store_id, sizeof(manifest->store_id)) ||
	    !nonzero(manifest->super_id, sizeof(manifest->super_id)) ||
	    !nonzero(manifest->file_id, sizeof(manifest->file_id)) ||
	    !manifest->inode_no || !manifest->sequence ||
	    manifest->high_water > REFFS_V4_MANIFEST_MAX_CHUNKS ||
	    manifest->count > REFFS_V4_MANIFEST_MAX_ENTRIES)
		return -EINVAL;
	for (uint32_t i = 0; i < manifest->count; i++) {
		const struct reffs_v4_manifest_entry *entry =
			&manifest->entries[i];

		if ((i && entry->index <= previous) ||
		    entry->index >= manifest->high_water ||
		    !reference_valid(&entry->committed) ||
		    !reference_valid(&entry->private_ref) ||
		    !reference_valid(&entry->predecessor) ||
		    (reference_empty(&entry->committed) &&
		     reference_empty(&entry->private_ref)))
			return -EINVAL;
		previous = entry->index;
	}
	size = REFFS_V4_MANIFEST_HEADER_LEN +
	       (size_t)manifest->count * REFFS_V4_MANIFEST_ENTRY_LEN +
	       REFFS_V4_MANIFEST_SEAL_LEN;
	if (capacity < size)
		return -ENOSPC;
	staged = malloc(size);
	if (!staged)
		return -ENOMEM;
	memcpy(staged, manifest_magic, sizeof(manifest_magic));
	put_u32(staged + 8, 4);
	put_u32(staged + 12, 1);
	put_u32(staged + 16, REFFS_V4_MANIFEST_HEADER_LEN);
	memcpy(staged + 20, manifest->store_id, 16);
	memcpy(staged + 36, manifest->super_id, 16);
	memcpy(staged + 52, manifest->file_id, 16);
	put_u64(staged + 68, manifest->inode_no);
	put_u64(staged + 76, manifest->sequence);
	put_u64(staged + 84, manifest->high_water);
	put_u32(staged + 92, manifest->count);
	for (uint32_t i = 0; i < manifest->count; i++) {
		const struct reffs_v4_manifest_entry *entry =
			&manifest->entries[i];
		uint8_t *p = staged + REFFS_V4_MANIFEST_HEADER_LEN +
			     (size_t)i * REFFS_V4_MANIFEST_ENTRY_LEN;

		put_u64(p, entry->index);
		encode_ref(p + 8, &entry->committed);
		encode_ref(p + 48, &entry->private_ref);
		encode_ref(p + 88, &entry->predecessor);
	}
	if (!SHA256(staged, size - REFFS_V4_MANIFEST_SEAL_LEN,
		    staged + size - REFFS_V4_MANIFEST_SEAL_LEN)) {
		free(staged);
		return -EIO;
	}
	memcpy(bytes, staged, size);
	*length = size;
	free(staged);
	return 0;
}

int reffs_v4_manifest_decode(const uint8_t *bytes, size_t length,
			     struct reffs_v4_manifest **result)
{
	if (!bytes || !result ||
	    length <
		    REFFS_V4_MANIFEST_HEADER_LEN + REFFS_V4_MANIFEST_SEAL_LEN ||
	    length > REFFS_V4_MANIFEST_MAX_LEN)
		return -EINVAL;
	if (memcmp(bytes, manifest_magic, sizeof(manifest_magic)) ||
	    get_u32(bytes + 8) != 4 || get_u32(bytes + 12) != 1 ||
	    get_u32(bytes + 16) != REFFS_V4_MANIFEST_HEADER_LEN ||
	    !nonzero(bytes + 20, 16) || !nonzero(bytes + 36, 16) ||
	    !nonzero(bytes + 52, 16) || !get_u64(bytes + 68) ||
	    !get_u64(bytes + 76))
		return -EBADMSG;
	uint64_t high_water = get_u64(bytes + 84);
	uint32_t count = get_u32(bytes + 92);
	if (high_water > REFFS_V4_MANIFEST_MAX_CHUNKS ||
	    count > REFFS_V4_MANIFEST_MAX_ENTRIES ||
	    length != REFFS_V4_MANIFEST_HEADER_LEN +
			      (size_t)count * REFFS_V4_MANIFEST_ENTRY_LEN +
			      REFFS_V4_MANIFEST_SEAL_LEN)
		return -EBADMSG;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	if (!SHA256(bytes, length - REFFS_V4_MANIFEST_SEAL_LEN, digest) ||
	    CRYPTO_memcmp(digest, bytes + length - REFFS_V4_MANIFEST_SEAL_LEN,
			  REFFS_V4_MANIFEST_SEAL_LEN))
		return -EBADMSG;
	struct reffs_v4_manifest *tmp = calloc(
		1, sizeof(*tmp) + (size_t)count * sizeof(tmp->entries[0]));
	if (!tmp)
		return -ENOMEM;
	memcpy(tmp->store_id, bytes + 20, 16);
	memcpy(tmp->super_id, bytes + 36, 16);
	memcpy(tmp->file_id, bytes + 52, 16);
	tmp->inode_no = get_u64(bytes + 68);
	tmp->sequence = get_u64(bytes + 76);
	tmp->high_water = high_water;
	tmp->count = count;
	uint64_t previous = 0;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *p = bytes + REFFS_V4_MANIFEST_HEADER_LEN +
				   (size_t)i * REFFS_V4_MANIFEST_ENTRY_LEN;
		struct reffs_v4_manifest_entry *entry = &tmp->entries[i];
		entry->index = get_u64(p);
		parse_ref(&entry->committed, p + 8);
		parse_ref(&entry->private_ref, p + 48);
		parse_ref(&entry->predecessor, p + 88);
		if ((i && entry->index <= previous) ||
		    entry->index >= high_water ||
		    !reference_valid(&entry->committed) ||
		    !reference_valid(&entry->private_ref) ||
		    !reference_valid(&entry->predecessor) ||
		    (reference_empty(&entry->committed) &&
		     reference_empty(&entry->private_ref))) {
			free(tmp);
			return -EBADMSG;
		}
		previous = entry->index;
	}
	*result = tmp;
	return 0;
}

void reffs_v4_manifest_free(struct reffs_v4_manifest *manifest)
{
	free(manifest);
}
