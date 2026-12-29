/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <string.h>

#include "nfs4/v4_cold_select.h"
#include "nfs4/v4_generation_join.h"

static int object_key_compare(uint64_t index, uint64_t generation_id,
			      const struct reffs_v4_cold_object *object)
{
	if (index != object->index)
		return index < object->index ? -1 : 1;
	if (generation_id != object->generation_id)
		return generation_id < object->generation_id ? -1 : 1;
	return 0;
}

static const struct reffs_v4_cold_object *find_object(
		const struct reffs_v4_cold_object *objects, size_t count,
		uint64_t index, uint64_t generation_id)
{
	size_t left = 0, right = count;

	while (left < right) {
		size_t mid = left + (right - left) / 2;
		int cmp = object_key_compare(index, generation_id, &objects[mid]);

		if (cmp > 0)
			left = mid + 1;
		else
			right = mid;
	}
	return left < count &&
		!object_key_compare(index, generation_id, &objects[left]) ?
		&objects[left] : NULL;
}

static int check_references(const struct reffs_v4_manifest *manifest,
			    const struct reffs_v4_cold_object *objects,
			    size_t object_count)
{
	for (uint32_t i = 0; i < manifest->count; i++) {
		const struct reffs_v4_manifest_entry *entry = &manifest->entries[i];
		const struct reffs_v4_manifest_ref *refs[3] = {
			&entry->committed, &entry->private_ref, &entry->predecessor
		};

		for (unsigned int role = 0; role < 3; role++) {
			const struct reffs_v4_cold_object *object;
			struct reffs_v4_generation decoded;
			int ret;

			if (!refs[role]->generation_id)
				continue;
			object = find_object(objects, object_count, entry->index,
						    refs[role]->generation_id);
			if (!object)
				return -EBADMSG;
			ret = reffs_v4_generation_join(manifest, entry->index,
							 (enum reffs_v4_generation_role)role,
							 object->bytes, object->length,
							 &decoded);
			if (ret)
				return ret;
		}
	}
	return 0;
}

int reffs_v4_cold_select(const struct reffs_v4_cold_slot slots[2],
			 const struct reffs_v4_cold_object *objects,
			 size_t object_count,
			 struct reffs_v4_manifest **result,
			 unsigned int *selected_slot)
{
	struct reffs_v4_manifest *manifest[2] = { NULL, NULL };
	unsigned int winner = 0;
	int ret = -EINVAL;

	if (!slots || !result || !selected_slot ||
	    object_count > REFFS_V4_COLD_MAX_OBJECTS ||
	    (object_count && !objects))
		return ret;
	for (size_t i = 0; i < object_count; i++) {
		if (!objects[i].bytes ||
		    objects[i].length > REFFS_V4_GENERATION_MAX_LEN ||
		    !objects[i].generation_id ||
		    (i && object_key_compare(objects[i-1].index,
					 objects[i-1].generation_id,
					 &objects[i]) >= 0))
			return ret;
	}
	for (unsigned int i = 0; i < 2; i++) {
		if (!slots[i].bytes && !slots[i].length)
			continue;
		if (!slots[i].bytes || !slots[i].length) {
			ret = -EINVAL;
			goto out;
		}
		ret = reffs_v4_manifest_decode(slots[i].bytes, slots[i].length,
					       &manifest[i]);
		if (ret)
			goto out;
		ret = check_references(manifest[i], objects, object_count);
		if (ret)
			goto out;
	}
	if (!manifest[0] && !manifest[1]) {
		ret = -ENOENT;
		goto out;
	}
	if (manifest[0] && manifest[1]) {
		if (memcmp(manifest[0]->store_id, manifest[1]->store_id, 16) ||
		    memcmp(manifest[0]->super_id, manifest[1]->super_id, 16) ||
		    memcmp(manifest[0]->file_id, manifest[1]->file_id, 16) ||
		    manifest[0]->inode_no != manifest[1]->inode_no) {
			ret = -EBADMSG;
			goto out;
		}
		if (manifest[1]->sequence > manifest[0]->sequence)
			winner = 1;
		else if (manifest[1]->sequence == manifest[0]->sequence &&
			 (slots[0].length != slots[1].length ||
			  memcmp(slots[0].bytes, slots[1].bytes, slots[0].length))) {
			ret = -EBADMSG;
			goto out;
		}
	} else if (manifest[1]) {
		winner = 1;
	}
	*result = manifest[winner];
	*selected_slot = winner;
	manifest[winner] = NULL;
	ret = 0;
out:
	reffs_v4_manifest_free(manifest[0]);
	reffs_v4_manifest_free(manifest[1]);
	return ret;
}

int reffs_v4_cold_inode_join(const struct reffs_v4_inode_record *inode,
			     const struct reffs_v4_cold_slot slots[2],
			     const struct reffs_v4_cold_object *objects,
			     size_t object_count,
			     struct reffs_v4_manifest **result,
			     unsigned int *selected_slot)
{
	struct reffs_v4_manifest *selected = NULL;
	unsigned int slot;
	int ret;

	if (!inode || !result || !selected_slot)
		return -EINVAL;
	if (inode->phase != REFFS_V4_INODE_ENABLED)
		return -EACCES;
	ret = reffs_v4_cold_select(slots, objects, object_count,
				   &selected, &slot);
	if (ret)
		return ret;
	if (memcmp(inode->store_id, selected->store_id, 16) ||
	    memcmp(inode->super_id, selected->super_id, 16) ||
	    memcmp(inode->file_id, selected->file_id, 16) ||
	    inode->inode_no != selected->inode_no) {
		reffs_v4_manifest_free(selected);
		return -EBADMSG;
	}
	*result = selected;
	*selected_slot = slot;
	return 0;
}
