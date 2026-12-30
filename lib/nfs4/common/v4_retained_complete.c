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

#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_retained_generation_file.h"
#include "reffs/filehandle_v2.h"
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
			if (decoded.algorithm != manifest->checksum_algorithm)
				return -EBADMSG;
		}
	}
	return 0;
}

static int retained_complete_inspect(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd,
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
	if (root_dirfd >= 0)
		ret = reffs_v4_native_binding_read_held_at(
			backend_path, root_dirfd, state_dirfd, &binding);
	else
		ret = reffs_v4_native_binding_read_at(backend_path,
						      state_dirfd, &binding);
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

int reffs_v4_retained_complete_inspect_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	return retained_complete_inspect(backend_path, -1, state_dirfd,
					 inode_dirfd, inode_name, inode_no,
					 max_rows, binding_result, inode_result,
					 manifest_result);
}

int reffs_v4_retained_complete_inspect_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	uint32_t max_rows, struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	if (root_dirfd < 0)
		return -EINVAL;
	return retained_complete_inspect(backend_path, root_dirfd, state_dirfd,
					 inode_dirfd, inode_name, inode_no,
					 max_rows, binding_result, inode_result,
					 manifest_result);
}

static int retained_complete_resolve_handle(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd,
	const char *inode_name, const uint8_t *handle_bytes, size_t handle_len,
	uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_native_binding binding;
	struct reffs_v4_inode_record inode;
	struct reffs_filehandle_v2 handle;
	int ret;

	if (!handle_bytes || !superblock_no || !binding_result ||
	    !inode_result || !manifest_result)
		return -EINVAL;
	ret = reffs_filehandle_v2_decode(handle_bytes, handle_len, &handle);
	if (ret)
		return ret;
	if (handle.superblock_no != superblock_no)
		return -EBADMSG;
	ret = retained_complete_inspect(
		backend_path, root_dirfd, state_dirfd, inode_dirfd, inode_name,
		handle.inode_no, max_rows, &binding, &inode, &manifest);
	if (ret)
		return ret;
	if (memcmp(handle.store_id, binding.store_id, 16) ||
	    memcmp(handle.filesystem_id, binding.super_id, 16) ||
	    memcmp(handle.birth_id, inode.file_id, 16)) {
		reffs_v4_retained_manifest_free(manifest);
		return -EBADMSG;
	}
	*binding_result = binding;
	*inode_result = inode;
	*manifest_result = manifest;
	return 0;
}

int reffs_v4_retained_complete_resolve_handle_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, const uint8_t *handle_bytes, size_t handle_len,
	uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	return retained_complete_resolve_handle(backend_path, -1, state_dirfd,
						inode_dirfd, inode_name,
						handle_bytes, handle_len,
						superblock_no, max_rows,
						binding_result, inode_result,
						manifest_result);
}

int reffs_v4_retained_complete_resolve_handle_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, const uint8_t *handle_bytes,
	size_t handle_len, uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	if (root_dirfd < 0)
		return -EINVAL;
	return retained_complete_resolve_handle(backend_path, root_dirfd,
						state_dirfd, inode_dirfd,
						inode_name, handle_bytes,
						handle_len, superblock_no,
						max_rows, binding_result,
						inode_result, manifest_result);
}
