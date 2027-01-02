/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <openssl/sha.h>

#include "reffs/v4_retained_root_codec.h"

static int
retained_current_plan(const struct reffs_v4_inode_record *inode,
		      const uint8_t *old_current, size_t old_current_len,
		      const uint8_t *old_manifest, size_t old_manifest_len,
		      const uint8_t *successor_manifest,
		      size_t successor_manifest_len, uint32_t max_rows,
		      const uint64_t *changed_indices, uint32_t changed_count,
		      uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *prior = NULL, *next = NULL;
	struct reffs_v4_retained_current selected = { 0 };
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (!inode || inode->phase != REFFS_V4_INODE_ENABLED || !old_current ||
	    !old_manifest || !successor_manifest || !out)
		return -EINVAL;
	ret = reffs_v4_retained_root_join(inode, old_current, old_current_len,
					  old_manifest, old_manifest_len,
					  max_rows, &prior);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(
		successor_manifest, successor_manifest_len, max_rows, &next);
	if (ret)
		goto out;
	if (prior->sequence == UINT64_MAX ||
	    next->sequence != prior->sequence + 1 ||
	    next->high_water < prior->high_water ||
	    memcmp(next->manifest_id, prior->manifest_id, 16) == 0 ||
	    memcmp(next->store_id, prior->store_id, 16) ||
	    memcmp(next->super_id, prior->super_id, 16) ||
	    memcmp(next->file_id, prior->file_id, 16) ||
	    next->inode_no != prior->inode_no ||
	    next->nominal_stride != prior->nominal_stride ||
	    next->checksum_algorithm != prior->checksum_algorithm) {
		ret = -EBADMSG;
		goto out;
	}
	if (changed_indices) {
		ret = reffs_v4_retained_write_delta_validate(
			prior, next, changed_indices, changed_count);
		if (ret)
			goto out;
	}
	memcpy(selected.store_id, next->store_id, 16);
	memcpy(selected.file_id, next->file_id, 16);
	memcpy(selected.manifest_id, next->manifest_id, 16);
	selected.sequence = next->sequence;
	if (!SHA256(successor_manifest, successor_manifest_len,
		    selected.manifest_digest)) {
		ret = -EIO;
		goto out;
	}
	ret = reffs_v4_retained_current_encode(&selected, staged);
	if (!ret)
		memcpy(out, staged, sizeof(staged));
out:
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(prior);
	return ret;
}

int reffs_v4_retained_successor_current_plan(
	const struct reffs_v4_inode_record *inode, const uint8_t *old_current,
	size_t old_current_len, const uint8_t *old_manifest,
	size_t old_manifest_len, const uint8_t *successor_manifest,
	size_t successor_manifest_len, uint32_t max_rows,
	uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN])
{
	return retained_current_plan(inode, old_current, old_current_len,
				     old_manifest, old_manifest_len,
				     successor_manifest, successor_manifest_len,
				     max_rows, NULL, 0, out);
}

int reffs_v4_retained_write_current_plan(
	const struct reffs_v4_inode_record *inode, const uint8_t *old_current,
	size_t old_current_len, const uint8_t *old_manifest,
	size_t old_manifest_len, const uint8_t *successor_manifest,
	size_t successor_manifest_len, uint32_t max_rows,
	const uint64_t *changed_indices, uint32_t changed_count,
	uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN])
{
	if (!changed_indices || !changed_count)
		return -EINVAL;
	return retained_current_plan(inode, old_current, old_current_len,
				     old_manifest, old_manifest_len,
				     successor_manifest, successor_manifest_len,
				     max_rows, changed_indices, changed_count,
				     out);
}

int reffs_v4_retained_lifecycle_current_plan(
	const struct reffs_v4_inode_record *inode, const uint8_t *old_current,
	size_t old_current_len, const uint8_t *old_manifest,
	size_t old_manifest_len, const uint8_t *successor_manifest,
	size_t successor_manifest_len, uint32_t max_rows,
	enum reffs_v4_retained_lifecycle_step step,
	const uint64_t *changed_indices, uint32_t changed_count,
	uint8_t out[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *prior = NULL, *next = NULL;
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (!out || !changed_indices || !changed_count)
		return -EINVAL;
	ret = retained_current_plan(inode, old_current, old_current_len,
				    old_manifest, old_manifest_len,
				    successor_manifest, successor_manifest_len,
				    max_rows, NULL, 0, staged);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(old_manifest, old_manifest_len,
						max_rows, &prior);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(
		successor_manifest, successor_manifest_len, max_rows, &next);
	if (ret)
		goto out;
	ret = reffs_v4_retained_lifecycle_delta_validate(
		prior, next, step, changed_indices, changed_count);
	if (!ret)
		memcpy(out, staged, sizeof(staged));
out:
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(prior);
	return ret;
}
