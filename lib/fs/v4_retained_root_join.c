/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v4_retained_root_codec.h"

int reffs_v4_retained_root_join(const struct reffs_v4_inode_record *inode,
				const uint8_t *current_bytes,
				size_t current_length,
				const uint8_t *manifest_bytes,
				size_t manifest_length, uint32_t max_rows,
				struct reffs_v4_retained_manifest **result)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_retained_current current;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	int ret;

	if (!inode || !current_bytes || !manifest_bytes || !result ||
	    (inode->phase != REFFS_V4_INODE_PREPARING &&
	     inode->phase != REFFS_V4_INODE_ENABLED))
		return -EINVAL;
	ret = reffs_v4_retained_current_decode(current_bytes, current_length,
					       &current);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(manifest_bytes, manifest_length,
						max_rows, &manifest);
	if (ret)
		return ret;
	if (!SHA256(manifest_bytes, manifest_length, digest)) {
		ret = -EIO;
		goto out;
	}
	if (memcmp(inode->store_id, manifest->store_id, 16) ||
	    memcmp(inode->super_id, manifest->super_id, 16) ||
	    memcmp(inode->file_id, manifest->file_id, 16) ||
	    inode->inode_no != manifest->inode_no ||
	    memcmp(current.store_id, manifest->store_id, 16) ||
	    memcmp(current.file_id, manifest->file_id, 16) ||
	    memcmp(current.manifest_id, manifest->manifest_id, 16) ||
	    current.sequence != manifest->sequence ||
	    CRYPTO_memcmp(current.manifest_digest, digest, sizeof(digest))) {
		ret = -EBADMSG;
		goto out;
	}
	*result = manifest;
	return 0;
out:
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}
