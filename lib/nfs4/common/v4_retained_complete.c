/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_retained_generation_file.h"
#include "reffs/v4_retained_root_file.h"

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static int check_references(int dirfd,
			    const struct reffs_v4_retained_manifest *manifest)
{
	for (uint32_t i = 0; i < manifest->count; i++) {
		const struct reffs_v4_retained_row *row = &manifest->rows[i];
		const uint8_t *ids[] = { row->visible_id, row->successor_id,
					 row->predecessor_id };

		for (unsigned int role = 0; role < 3; role++) {
			struct reffs_v4_retained_generation decoded;
			uint8_t *bytes = NULL;
			size_t length = 0;
			int ret;

			if (!nonzero_id(ids[role]))
				continue;
			ret = reffs_v4_retained_generation_read_join_at(
				dirfd, manifest, row->index,
				(enum reffs_v4_retained_generation_role)role,
				&bytes, &length, &decoded);
			free(bytes);
			if (ret)
				return ret == -ENOENT ? -EBADMSG : ret;
		}
	}
	return 0;
}

int reffs_v4_retained_complete_inspect_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_native_binding binding;
	struct reffs_v4_inode_record inode;
	int ret;

	if (!backend_path || state_dirfd < 0 || inode_dirfd < 0 ||
	    !inode_name || !inode_no || max_rows > REFFS_V4_RETAINED_MAX_ROWS ||
	    !binding_result || !inode_result || !manifest_result)
		return -EINVAL;
	ret = reffs_v4_native_binding_read_at(backend_path, state_dirfd,
					      &binding);
	if (ret)
		return ret;
	if (binding.phase != REFFS_V4_NATIVE_ENABLED)
		return -EAGAIN;
	ret = reffs_v4_retained_root_select_at(inode_dirfd, inode_name,
					       binding.store_id,
					       binding.super_id, inode_no,
					       max_rows, &inode, &manifest);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_ENABLED) {
		ret = -EAGAIN;
		goto out;
	}
	ret = check_references(inode_dirfd, manifest);
	if (ret)
		goto out;
	*binding_result = binding;
	*inode_result = inode;
	*manifest_result = manifest;
	return 0;
out:
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}
