/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nfs4/v4_return_directory.h"

__attribute__((weak)) int reffs_v4_return_directory_sync_dir(int dirfd)
{
	return fsync(dirfd);
}

static void return_name(const struct reffs_v4_retained_owner *owner,
			char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN])
{
	static const char hex[] = "0123456789abcdef";
	uint64_t inode_no = owner->native.inode.inode_no;

	memcpy(name, "return-", 7);
	for (unsigned int i = 0; i < 16; i++) {
		name[7 + i] = hex[(inode_no >> (60 - 4 * i)) & 15];
		name[24 + i * 2] = hex[owner->native.inode.file_id[i] >> 4];
		name[25 + i * 2] = hex[owner->native.inode.file_id[i] & 15];
	}
	name[23] = '-';
	name[56] = '\0';
}

static bool owner_valid(const struct reffs_v4_retained_owner *owner)
{
	return owner && owner->manifest && owner->native.backend_dirfd >= 0 &&
	       owner->native.root_dirfd >= 0 &&
	       owner->native.state_dirfd >= 0 &&
	       owner->native.binding.phase == REFFS_V4_NATIVE_ENABLED &&
	       owner->native.inode.phase == REFFS_V4_INODE_ENABLED &&
	       owner->native.inode.inode_no == owner->manifest->inode_no &&
	       !memcmp(owner->native.inode.store_id,
		       owner->native.binding.store_id, 16) &&
	       !memcmp(owner->manifest->store_id,
		       owner->native.binding.store_id, 16) &&
	       !memcmp(owner->native.inode.super_id,
		       owner->native.binding.super_id, 16) &&
	       !memcmp(owner->manifest->super_id,
		       owner->native.binding.super_id, 16) &&
	       !memcmp(owner->native.inode.file_id, owner->manifest->file_id,
		       16);
}

int reffs_v4_return_directory_recheck(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory)
{
	char expected[REFFS_V4_RETURN_DIRECTORY_NAME_LEN];
	struct stat selected, held;
	int fd, ret;

	if (!owner_valid(owner) || !backend_path || !state_path || !directory ||
	    directory->dirfd < 0)
		return -EINVAL;
	return_name(owner, expected);
	if (strcmp(directory->name, expected))
		return -EXDEV;
	ret = reffs_v4_native_root_owner_recheck(&owner->native, backend_path,
						 state_path);
	if (ret)
		return ret;
	fd = openat(owner->native.state_dirfd, expected,
		    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &selected) || fstat(directory->dirfd, &held))
		ret = -errno;
	else if (!S_ISDIR(held.st_mode) || selected.st_dev != held.st_dev ||
		 selected.st_ino != held.st_ino)
		ret = -EXDEV;
	else
		ret = 0;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

int reffs_v4_return_directory_open(const struct reffs_v4_retained_owner *owner,
				   const char *backend_path,
				   const char *state_path, bool create,
				   struct reffs_v4_return_directory *directory,
				   bool *created_visible)
{
	struct reffs_v4_return_directory opened = { .dirfd = -1 };
	int ret;

	if (created_visible)
		*created_visible = false;
	if (!owner_valid(owner) || !backend_path || !*backend_path ||
	    !state_path || !*state_path || !directory || !created_visible)
		return -EINVAL;
	ret = reffs_v4_native_root_owner_recheck(&owner->native, backend_path,
						 state_path);
	if (ret)
		return ret;
	return_name(owner, opened.name);
	if (create && mkdirat(owner->native.state_dirfd, opened.name, 0700)) {
		if (errno != EEXIST)
			return -errno;
	} else if (create) {
		*created_visible = true;
	}
	opened.dirfd = openat(owner->native.state_dirfd, opened.name,
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (opened.dirfd < 0)
		return -errno;
	if (create && reffs_v4_return_directory_sync_dir(opened.dirfd)) {
		ret = -errno;
		goto out;
	}
	if (create &&
	    reffs_v4_return_directory_sync_dir(owner->native.state_dirfd)) {
		ret = -errno;
		goto out;
	}
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						&opened);
	if (ret)
		goto out;
	*directory = opened;
	return 0;
out:
	close(opened.dirfd);
	return ret;
}

int reffs_v4_return_directory_close(struct reffs_v4_return_directory *directory)
{
	int ret;

	if (!directory || directory->dirfd < 0)
		return -EINVAL;
	ret = close(directory->dirfd) ? -errno : 0;
	directory->dirfd = -1;
	return ret;
}

int reffs_v4_return_directory_inventory(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], bool *accepted_out,
	size_t capacity, size_t *count)
{
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	bool *accepted = NULL;
	size_t found = 0;
	int ret;

	if (!count || (capacity && (!names_out || !accepted_out)) ||
	    capacity > SIZE_MAX / sizeof(*names))
		return -EINVAL;
	if (capacity) {
		names = calloc(capacity, sizeof(*names));
		accepted = calloc(capacity, sizeof(*accepted));
		if (!names || !accepted) {
			ret = -ENOMEM;
			goto out;
		}
	}
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		goto out;
	struct reffs_v4_return_scope scope;

	ret = reffs_v4_return_scope_read_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.binding.state_id,
		owner->native.inode.file_id, owner->native.inode.inode_no,
		&scope);
	if (ret)
		goto out;
	ret = reffs_v4_grant_return_scan_with_outcomes_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.inode.file_id,
		owner->native.inode.inode_no, max_entries, max_batch_bytes,
		names, accepted, capacity, &found);
	if (ret)
		goto out;
	ret = reffs_v4_return_scope_read_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.binding.state_id,
		owner->native.inode.file_id, owner->native.inode.inode_no,
		&scope);
	if (ret)
		goto out;
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		goto out;
	if (found) {
		memcpy(names_out, names, found * sizeof(*names));
		memcpy(accepted_out, accepted, found * sizeof(*accepted));
	}
	*count = found;
out:
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_publish_scope(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, bool *linked)
{
	struct reffs_v4_return_scope scope;
	int ret;

	if (linked)
		*linked = false;
	if (!linked)
		return -EINVAL;
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		return ret;
	memcpy(scope.store_id, owner->native.binding.store_id, 16);
	memcpy(scope.super_id, owner->native.binding.super_id, 16);
	memcpy(scope.state_id, owner->native.binding.state_id, 16);
	memcpy(scope.file_id, owner->native.inode.file_id, 16);
	scope.inode_no = owner->native.inode.inode_no;
	ret = reffs_v4_return_scope_publish_at(directory->dirfd, temp_name,
					       &scope, linked);
	if (ret)
		return ret;
	ret = reffs_v4_return_scope_read_at(directory->dirfd, scope.store_id,
					    scope.super_id, scope.state_id,
					    scope.file_id, scope.inode_no,
					    &scope);
	if (ret)
		return ret;
	return reffs_v4_return_directory_recheck(owner, backend_path,
						 state_path, directory);
}
