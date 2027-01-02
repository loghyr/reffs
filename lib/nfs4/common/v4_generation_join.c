/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "nfs4/v4_generation_join.h"

int reffs_v4_generation_join(const struct reffs_v4_manifest *manifest,
			     uint64_t index, enum reffs_v4_generation_role role,
			     const uint8_t *object_bytes, size_t object_length,
			     struct reffs_v4_generation *result)
{
	const struct reffs_v4_manifest_entry *entry = NULL;
	const struct reffs_v4_manifest_ref *ref;
	struct reffs_v4_generation tmp;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint32_t left, right;
	int ret;

	if (!manifest || !object_bytes || !result ||
	    role < REFFS_V4_COMMITTED || role > REFFS_V4_PREDECESSOR ||
	    manifest->count > REFFS_V4_MANIFEST_MAX_ENTRIES ||
	    index >= manifest->high_water)
		return -EINVAL;
	left = 0;
	right = manifest->count;
	while (left < right) {
		uint32_t mid = left + (right - left) / 2;

		if (manifest->entries[mid].index < index)
			left = mid + 1;
		else
			right = mid;
	}
	if (left < manifest->count && manifest->entries[left].index == index)
		entry = &manifest->entries[left];
	if (!entry)
		return -ENOENT;
	ref = role == REFFS_V4_COMMITTED ? &entry->committed :
	      role == REFFS_V4_PRIVATE	 ? &entry->private_ref :
					   &entry->predecessor;
	if (!ref->generation_id)
		return -ENOENT;
	ret = reffs_v4_generation_decode(object_bytes, object_length, &tmp);
	if (ret)
		return ret;
	if (tmp.inode_no != manifest->inode_no || tmp.index != index ||
	    tmp.generation_id != ref->generation_id ||
	    CRYPTO_memcmp(tmp.store_id, manifest->store_id, 16) ||
	    CRYPTO_memcmp(tmp.super_id, manifest->super_id, 16) ||
	    CRYPTO_memcmp(tmp.file_id, manifest->file_id, 16))
		return -EBADMSG;
	if (!SHA256(object_bytes, object_length, digest) ||
	    CRYPTO_memcmp(digest, ref->digest, sizeof(ref->digest)))
		return -EBADMSG;
	*result = tmp;
	return 0;
}
