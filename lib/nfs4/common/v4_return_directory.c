/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nfs4/v4_return_directory.h"
#include "nfs4/v4_grant_return_stage.h"
#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_issued_layout_io.h"
#include "nfs4/v4_return_outcome.h"

__attribute__((weak)) int reffs_v4_return_directory_sync_dir(int dirfd)
{
	return fsync(dirfd);
}

static void return_name(uint64_t inode_no, const uint8_t file_id[16],
			char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN])
{
	static const char hex[] = "0123456789abcdef";

	memcpy(name, "return-", 7);
	for (unsigned int i = 0; i < 16; i++) {
		name[7 + i] = hex[(inode_no >> (60 - 4 * i)) & 15];
		name[24 + i * 2] = hex[file_id[i] >> 4];
		name[25 + i * 2] = hex[file_id[i] & 15];
	}
	name[23] = '-';
	name[56] = '\0';
}

static bool scope_equal(const struct reffs_v4_return_scope *left,
			const struct reffs_v4_return_scope *right)
{
	return !memcmp(left->store_id, right->store_id, 16) &&
	       !memcmp(left->super_id, right->super_id, 16) &&
	       !memcmp(left->state_id, right->state_id, 16) &&
	       !memcmp(left->file_id, right->file_id, 16) &&
	       left->inode_no == right->inode_no;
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

static int return_hex(char digit)
{
	if (digit >= '0' && digit <= '9')
		return digit - '0';
	if (digit >= 'a' && digit <= 'f')
		return digit - 'a' + 10;
	return -1;
}

static int return_name_identity(const char *name, uint64_t *inode_no,
				uint8_t file_id[16])
{
	uint64_t number = 0;
	uint8_t any = 0;
	int digit;

	if (strlen(name) != REFFS_V4_RETURN_DIRECTORY_NAME_LEN - 1 ||
	    strncmp(name, "return-", 7) || name[23] != '-')
		return -EBADMSG;
	for (unsigned int i = 7; i < 23; i++) {
		digit = return_hex(name[i]);
		if (digit < 0)
			return -EBADMSG;
		number = (number << 4) | (unsigned int)digit;
	}
	for (unsigned int i = 0; i < 16; i++) {
		int high = return_hex(name[24 + i * 2]);
		int low = return_hex(name[25 + i * 2]);

		if (high < 0 || low < 0)
			return -EBADMSG;
		file_id[i] = (high << 4) | low;
		any |= file_id[i];
	}
	if (!number || !any)
		return -EBADMSG;
	*inode_no = number;
	return 0;
}

static int compare_return_child(const void *left, const void *right)
{
	const struct reffs_v4_return_child *a = left, *b = right;

	return strcmp(a->name, b->name);
}

int reffs_v4_return_directory_discover_store(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, size_t max_entries,
	struct reffs_v4_return_child *out, size_t capacity, size_t *count)
{
	struct reffs_v4_return_child *staged = NULL;
	struct dirent *entry;
	DIR *directory;
	size_t entries = 0, found = 0;
	int fd, ret;

	if (!root || root->backend_dirfd < 0 || root->root_dirfd < 0 ||
	    root->state_dirfd < 0 ||
	    root->binding.phase != REFFS_V4_NATIVE_ENABLED || !backend_path ||
	    !state_path || !count || max_entries > 65536 || capacity > 65536 ||
	    (capacity && !out) || capacity > SIZE_MAX / sizeof(*staged))
		return -EINVAL;
	if (capacity) {
		staged = calloc(capacity, sizeof(*staged));
		if (!staged)
			return -ENOMEM;
	}
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out;
	/* A fresh description does not alter the held state directory offset. */
	fd = openat(root->state_dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}
	directory = fdopendir(fd);
	if (!directory) {
		ret = -errno;
		close(fd);
		goto out;
	}
	for (;;) {
		struct stat before, held, after;
		uint8_t file_id[16];
		uint64_t inode_no;
		int child;

		errno = 0;
		entry = readdir(directory);
		if (!entry) {
			if (errno)
				ret = -errno;
			break;
		}
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		if (entries++ == max_entries) {
			ret = -E2BIG;
			break;
		}
		if (strncmp(entry->d_name, "return-", 7))
			continue;
		ret = return_name_identity(entry->d_name, &inode_no, file_id);
		if (ret)
			break;
		if (found == capacity) {
			ret = -ENOSPC;
			break;
		}
		if (fstatat(root->state_dirfd, entry->d_name, &before,
			    AT_SYMLINK_NOFOLLOW)) {
			ret = -errno;
			break;
		}
		if (!S_ISDIR(before.st_mode)) {
			ret = -EBADMSG;
			break;
		}
		child = openat(root->state_dirfd, entry->d_name,
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		if (child < 0) {
			ret = -errno;
			break;
		}
		if (fstat(child, &held))
			ret = -errno;
		else if (held.st_dev != before.st_dev ||
			 held.st_ino != before.st_ino)
			ret = -EXDEV;
		if (!ret)
			ret = reffs_v4_return_scope_read_at(
				child, root->binding.store_id,
				root->binding.super_id, root->binding.state_id,
				file_id, inode_no, &staged[found].scope);
		if (!ret && fstatat(root->state_dirfd, entry->d_name, &after,
				    AT_SYMLINK_NOFOLLOW))
			ret = -errno;
		if (!ret && (after.st_dev != held.st_dev ||
			     after.st_ino != held.st_ino))
			ret = -EXDEV;
		if (close(child) && !ret)
			ret = -errno;
		if (ret)
			break;
		memcpy(staged[found++].name, entry->d_name,
		       REFFS_V4_RETURN_DIRECTORY_NAME_LEN);
	}
	if (closedir(directory) && !ret)
		ret = -errno;
	if (ret)
		goto out;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out;
	if (found > 1)
		qsort(staged, found, sizeof(*staged), compare_return_child);
	if (found)
		memcpy(out, staged, found * sizeof(*out));
	*count = found;
out:
	free(staged);
	return ret;
}

int reffs_v4_return_directory_discover(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path, size_t max_entries,
	struct reffs_v4_return_child *out, size_t capacity, size_t *count)
{
	if (!owner_valid(owner))
		return -EINVAL;
	return reffs_v4_return_directory_discover_store(&owner->native,
							backend_path,
							state_path, max_entries,
							out, capacity, count);
}

int reffs_v4_return_directory_recheck_joined(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory)
{
	struct reffs_v4_return_scope expected = { 0 }, actual;
	char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN];
	struct stat selected, held;
	int ret;

	if (!root || !file || !file->manifest || !discovered || !directory ||
	    directory->dirfd < 0 || root->state_dirfd < 0 ||
	    root->binding.phase != REFFS_V4_NATIVE_ENABLED ||
	    file->inode.phase != REFFS_V4_INODE_ENABLED)
		return -EINVAL;
	ret = reffs_v4_retained_file_child_recheck(root, backend_path,
						   state_path, file);
	if (ret)
		return ret;
	if (memcmp(file->inode.store_id, root->binding.store_id, 16) ||
	    memcmp(file->inode.super_id, root->binding.super_id, 16) ||
	    memcmp(file->manifest->store_id, root->binding.store_id, 16) ||
	    memcmp(file->manifest->super_id, root->binding.super_id, 16) ||
	    memcmp(file->manifest->file_id, file->inode.file_id, 16) ||
	    file->manifest->inode_no != file->inode.inode_no)
		return -EXDEV;
	return_name(file->inode.inode_no, file->inode.file_id, name);
	if (memcmp(directory->name, name, sizeof(name)) ||
	    memcmp(discovered->name, name, sizeof(name)))
		return -EXDEV;
	memcpy(expected.store_id, root->binding.store_id, 16);
	memcpy(expected.super_id, root->binding.super_id, 16);
	memcpy(expected.state_id, root->binding.state_id, 16);
	memcpy(expected.file_id, file->inode.file_id, 16);
	expected.inode_no = file->inode.inode_no;
	if (!scope_equal(&discovered->scope, &expected))
		return -EXDEV;
	if (fstatat(root->state_dirfd, name, &selected, AT_SYMLINK_NOFOLLOW) ||
	    fstat(directory->dirfd, &held))
		return -errno;
	if (!S_ISDIR(selected.st_mode) || !S_ISDIR(held.st_mode) ||
	    selected.st_dev != held.st_dev || selected.st_ino != held.st_ino)
		return -EXDEV;
	ret = reffs_v4_return_scope_read_at(
		directory->dirfd, root->binding.store_id,
		root->binding.super_id, root->binding.state_id,
		file->inode.file_id, file->inode.inode_no, &actual);
	if (ret)
		return ret;
	if (!scope_equal(&actual, &discovered->scope))
		return -EXDEV;
	if (fstatat(root->state_dirfd, name, &selected, AT_SYMLINK_NOFOLLOW))
		return -errno;
	if (!S_ISDIR(selected.st_mode) || selected.st_dev != held.st_dev ||
	    selected.st_ino != held.st_ino)
		return -EXDEV;
	return reffs_v4_retained_file_child_recheck(root, backend_path,
						    state_path, file);
}

int reffs_v4_return_directory_open_joined(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	struct reffs_v4_return_directory *directory)
{
	struct reffs_v4_return_directory opened = { .dirfd = -1 };
	int ret;

	if (!root || !file || !discovered || !directory)
		return -EINVAL;
	return_name(file->inode.inode_no, file->inode.file_id, opened.name);
	if (memcmp(discovered->name, opened.name, sizeof(opened.name)))
		return -EXDEV;
	ret = reffs_v4_retained_file_child_recheck(root, backend_path,
						   state_path, file);
	if (ret)
		return ret;
	opened.dirfd = openat(root->state_dirfd, opened.name,
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (opened.dirfd < 0)
		return -errno;
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, &opened);
	if (ret) {
		close(opened.dirfd);
		return ret;
	}
	*directory = opened;
	return 0;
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
	return_name(owner->native.inode.inode_no, owner->native.inode.file_id,
		    expected);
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
	return_name(owner->native.inode.inode_no, owner->native.inode.file_id,
		    opened.name);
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

int reffs_v4_return_directory_obligations(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes, struct reffs_v4_repair_obligation *out,
	size_t capacity, size_t *count)
{
	struct reffs_v4_repair_obligation *staged = NULL;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	bool *accepted = NULL;
	size_t found = 0, used = 0, staged_capacity;
	int ret;

	if (!count || !max_entries || max_entries > 1024 || (capacity && !out))
		return -EINVAL;
	staged_capacity = capacity < max_entries * 32 ? capacity :
							max_entries * 32;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	if (staged_capacity)
		staged = calloc(staged_capacity, sizeof(*staged));
	if (!names || !accepted || (staged_capacity && !staged)) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = reffs_v4_return_directory_inventory(
		owner, backend_path, state_path, directory, max_entries,
		max_batch_bytes, names, accepted, max_entries, &found);
	if (ret)
		goto out_free;
	for (size_t i = 0; i < found; i++) {
		struct reffs_v4_ioerr_receipt reports[32];
		struct reffs_v4_ioerr_batch batch;
		uint8_t seals[32 * 32];
		char outcome[REFFS_V4_RETURN_OUTCOME_NAME_LEN];

		if (!accepted[i])
			continue;
		ret = reffs_v4_return_outcome_name(names[i], outcome);
		if (ret)
			goto out_free;
		ret = reffs_v4_return_outcome_read_at(
			directory->dirfd, outcome,
			owner->native.binding.store_id,
			owner->native.binding.super_id,
			owner->native.inode.file_id,
			owner->native.inode.inode_no, max_batch_bytes, &batch,
			seals, sizeof(seals), reports, 32);
		if (ret)
			goto out_free;
		if (batch.receipt_count > staged_capacity - used) {
			ret = -ENOSPC;
			goto out_free;
		}
		for (uint32_t j = 0; j < batch.receipt_count; j++) {
			memcpy(staged[used].batch_name, names[i],
			       sizeof(staged[used].batch_name));
			staged[used].grant_serial = batch.grant_serial;
			staged[used].ordinal = j;
			staged[used++].report = reports[j];
		}
	}
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		goto out_free;
	if (used)
		memcpy(out, staged, used * sizeof(*out));
	*count = used;
out_free:
	free(staged);
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_obligations_joined(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes, struct reffs_v4_repair_obligation *out,
	size_t capacity, size_t *count)
{
	struct reffs_v4_repair_obligation *staged = NULL;
	struct reffs_v4_retained_owner selected;
	size_t staged_capacity, found = 0;
	int ret;

	if (!root || !file || !file->manifest || !count || !max_entries ||
	    max_entries > 1024 || (capacity && !out) ||
	    capacity > SIZE_MAX / sizeof(*staged))
		return -EINVAL;
	staged_capacity = capacity < max_entries * 32 ? capacity :
							max_entries * 32;
	if (staged_capacity) {
		staged = calloc(staged_capacity, sizeof(*staged));
		if (!staged)
			return -ENOMEM;
	}
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (ret)
		goto out_free;
	selected.native = *root;
	selected.native.inode = file->inode;
	selected.manifest = file->manifest;
	ret = reffs_v4_return_directory_obligations(
		&selected, backend_path, state_path, directory, max_entries,
		max_batch_bytes, staged, staged_capacity, &found);
	if (ret)
		goto out_free;
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (ret)
		goto out_free;
	if (found)
		memcpy(out, staged, found * sizeof(*out));
	*count = found;
out_free:
	free(staged);
	return ret;
}

int reffs_v4_return_directory_obligations_store(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, size_t max_state_entries, size_t max_children,
	uint32_t max_rows, size_t max_child_entries, size_t max_batch_bytes,
	struct reffs_v4_store_obligation *out, size_t capacity, size_t *count)
{
	struct reffs_v4_return_child *children = NULL;
	struct reffs_v4_repair_obligation *reports = NULL;
	struct reffs_v4_store_obligation *staged = NULL;
	size_t found = 0, used = 0;
	int ret;

	if (!root || !count || !max_children || max_children > 1024 ||
	    !max_child_entries || max_child_entries > 1024 ||
	    max_rows > REFFS_V4_RETAINED_MAX_ROWS || capacity > 65536 ||
	    (capacity && !out) || capacity > SIZE_MAX / sizeof(*staged))
		return -EINVAL;
	children = calloc(max_children, sizeof(*children));
	if (capacity) {
		reports = calloc(capacity, sizeof(*reports));
		staged = calloc(capacity, sizeof(*staged));
	}
	if (!children || (capacity && (!reports || !staged))) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = reffs_v4_return_directory_discover_store(
		root, backend_path, state_path, max_state_entries, children,
		max_children, &found);
	if (ret)
		goto out_free;
	for (size_t i = 0; i < found; i++) {
		struct reffs_v4_retained_file_child file;
		struct reffs_v4_return_directory directory;
		size_t reported = 0;
		int close_ret;

		ret = reffs_v4_retained_file_child_open(
			root, backend_path, state_path,
			children[i].scope.inode_no, children[i].scope.file_id,
			max_rows, &file);
		if (ret)
			goto out_free;
		ret = reffs_v4_return_directory_open_joined(root, backend_path,
							    state_path, &file,
							    &children[i],
							    &directory);
		if (ret)
			goto close_file;
		ret = reffs_v4_return_directory_obligations_joined(
			root, backend_path, state_path, &file, &children[i],
			&directory, max_child_entries, max_batch_bytes, reports,
			capacity - used, &reported);
		close_ret = reffs_v4_return_directory_close(&directory);
		if (!ret && close_ret)
			ret = close_ret;
close_file:
		close_ret = reffs_v4_retained_file_child_close(&file);
		if (!ret && close_ret)
			ret = close_ret;
		if (ret)
			goto out_free;
		for (size_t j = 0; j < reported; j++) {
			staged[used].scope = children[i].scope;
			staged[used++].obligation = reports[j];
		}
	}
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out_free;
	if (used)
		memcpy(out, staged, used * sizeof(*out));
	*count = used;
out_free:
	free(staged);
	free(reports);
	free(children);
	return ret;
}

struct output_span {
	const void *ptr;
	size_t length;
};

static bool output_spans_overlap(struct output_span a, struct output_span b)
{
	uintptr_t first = (uintptr_t)a.ptr, second = (uintptr_t)b.ptr;

	if (!a.length || !b.length)
		return false;
	if (a.length > UINTPTR_MAX - first || b.length > UINTPTR_MAX - second)
		return true;
	return first < second + b.length && second < first + a.length;
}

static bool output_spans_conflict(const struct output_span *spans, size_t count)
{
	for (size_t i = 0; i < count; i++)
		for (size_t j = i + 1; j < count; j++)
			if (output_spans_overlap(spans[i], spans[j]))
				return true;
	return false;
}

int reffs_v4_store_cold_inventory(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_store_cold_limits *limits,
	struct reffs_v4_retained_file_identity *files, size_t file_capacity,
	size_t *file_count, struct reffs_v4_store_obligation *obligations,
	size_t obligation_capacity, size_t *obligation_count)
{
	struct reffs_v4_retained_file_identity *staged_files = NULL;
	struct reffs_v4_store_obligation *staged_obligations = NULL;
	size_t file_slots, found_files = 0, found_obligations = 0;
	int ret;

	if (!root || !backend_path || !state_path || !limits || !file_count ||
	    !obligation_count || file_count == obligation_count ||
	    (file_capacity && !files) ||
	    (obligation_capacity && !obligations) || file_capacity > 65536 ||
	    obligation_capacity > 65536 || limits->max_file_children > 65536 ||
	    !limits->max_return_children || limits->max_return_children > 1024)
		return -EINVAL;
	const struct output_span spans[] = {
		{ files, file_capacity * sizeof(*files) },
		{ obligations, obligation_capacity * sizeof(*obligations) },
		{ file_count, sizeof(*file_count) },
		{ obligation_count, sizeof(*obligation_count) },
	};

	if (output_spans_conflict(spans, sizeof(spans) / sizeof(spans[0])))
		return -EINVAL;
	file_slots = file_capacity < limits->max_file_children ?
			     file_capacity :
			     limits->max_file_children;
	if (file_slots) {
		staged_files = calloc(file_slots, sizeof(*staged_files));
		if (!staged_files)
			return -ENOMEM;
	}
	if (obligation_capacity) {
		staged_obligations = calloc(obligation_capacity,
					    sizeof(*staged_obligations));
		if (!staged_obligations) {
			ret = -ENOMEM;
			goto out;
		}
	}
	ret = reffs_v4_retained_file_discover_store(
		root, backend_path, state_path, limits->max_state_entries,
		limits->max_rows, staged_files, file_slots, &found_files);
	if (ret)
		goto out;
	ret = reffs_v4_return_directory_obligations_store(
		root, backend_path, state_path, limits->max_state_entries,
		limits->max_return_children, limits->max_rows,
		limits->max_return_entries, limits->max_batch_bytes,
		staged_obligations, obligation_capacity, &found_obligations);
	if (ret)
		goto out;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out;
	if (found_files)
		memcpy(files, staged_files, found_files * sizeof(*files));
	if (found_obligations)
		memcpy(obligations, staged_obligations,
		       found_obligations * sizeof(*obligations));
	*file_count = found_files;
	*obligation_count = found_obligations;
out:
	free(staged_obligations);
	free(staged_files);
	return ret;
}

int reffs_v4_store_grants_cold_inventory(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_store_cold_limits *limits,
	struct reffs_v4_store_grant *out, size_t capacity, uint8_t *body_slots,
	size_t body_bytes, size_t *count)
{
	struct reffs_v4_return_child *children = NULL;
	struct reffs_v4_issued_layout *grants = NULL;
	struct reffs_v4_return_scope *scopes = NULL;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	bool *accepted = NULL;
	uint8_t *bodies = NULL;
	size_t found = 0, used = 0;
	int ret;

	if (!root || !backend_path || !state_path || !limits || !count ||
	    !limits->max_state_entries || !limits->max_return_children ||
	    limits->max_return_children > 1024 || !limits->max_return_entries ||
	    limits->max_return_entries > 1024 ||
	    limits->max_rows > REFFS_V4_RETAINED_MAX_ROWS || capacity > 1024 ||
	    (capacity && (!out || !body_slots)))
		return -EINVAL;
	if (body_bytes < capacity * REFFS_V4_ISSUED_LAYOUT_MAX_BODY)
		return -ENOSPC;
	const struct output_span spans[] = {
		{ out, capacity * sizeof(*out) },
		{ body_slots, capacity ? body_bytes : 0 },
		{ count, sizeof(*count) },
	};

	if (output_spans_conflict(spans, sizeof(spans) / sizeof(spans[0])))
		return -EINVAL;
	children = calloc(limits->max_return_children, sizeof(*children));
	names = calloc(limits->max_return_entries, sizeof(*names));
	accepted = calloc(limits->max_return_entries, sizeof(*accepted));
	if (capacity) {
		grants = calloc(capacity, sizeof(*grants));
		scopes = calloc(capacity, sizeof(*scopes));
		bodies = calloc(capacity, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	}
	if (!children || !names || !accepted ||
	    (capacity && (!grants || !scopes || !bodies))) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = reffs_v4_return_directory_discover_store(
		root, backend_path, state_path, limits->max_state_entries,
		children, limits->max_return_children, &found);
	if (ret)
		goto out_free;
	for (size_t i = 0; i < found; i++) {
		struct reffs_v4_retained_file_child file;
		struct reffs_v4_return_directory directory;
		size_t batches = 0, reported = 0;
		int close_ret;

		ret = reffs_v4_retained_file_child_open(
			root, backend_path, state_path,
			children[i].scope.inode_no, children[i].scope.file_id,
			limits->max_rows, &file);
		if (ret)
			goto out_free;
		ret = reffs_v4_return_directory_open_joined(root, backend_path,
							    state_path, &file,
							    &children[i],
							    &directory);
		if (ret)
			goto close_file;
		{
			struct reffs_v4_retained_owner selected = {
				.native = *root,
				.manifest = file.manifest,
			};

			selected.native.inode = file.inode;
			ret = reffs_v4_return_directory_inventory(
				&selected, backend_path, state_path, &directory,
				limits->max_return_entries,
				limits->max_batch_bytes, names, accepted,
				limits->max_return_entries, &batches);
		}
		if (!ret)
			ret = reffs_v4_issued_layout_scan_at(
				directory.dirfd, root->binding.store_id,
				root->binding.super_id, file.inode.file_id,
				file.inode.inode_no,
				grants ? grants + used : NULL, capacity - used,
				bodies ?
					bodies +
						used * REFFS_V4_ISSUED_LAYOUT_MAX_BODY :
					NULL,
				(capacity - used) *
					REFFS_V4_ISSUED_LAYOUT_MAX_BODY,
				&reported);
		if (!ret)
			ret = reffs_v4_return_directory_recheck_joined(
				root, backend_path, state_path, &file,
				&children[i], &directory);
		close_ret = reffs_v4_return_directory_close(&directory);
		if (!ret && close_ret)
			ret = close_ret;
close_file:
		close_ret = reffs_v4_retained_file_child_close(&file);
		if (!ret && close_ret)
			ret = close_ret;
		if (ret)
			goto out_free;
		for (size_t j = 0; j < reported; j++)
			scopes[used + j] = children[i].scope;
		used += reported;
	}
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out_free;
	for (size_t i = 0; i < used; i++) {
		uint8_t *slot =
			body_slots + i * REFFS_V4_ISSUED_LAYOUT_MAX_BODY;

		memcpy(slot, grants[i].body, grants[i].body_len);
		out[i].scope = scopes[i];
		out[i].grant = grants[i];
		out[i].grant.body = slot;
	}
	*count = used;
out_free:
	free(bodies);
	free(scopes);
	free(grants);
	free(accepted);
	free(names);
	free(children);
	return ret;
}

int reffs_v4_store_cold_snapshot(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_store_cold_limits *limits,
	struct reffs_v4_retained_file_identity *files, size_t file_capacity,
	size_t *file_count, struct reffs_v4_store_obligation *obligations,
	size_t obligation_capacity, size_t *obligation_count,
	struct reffs_v4_store_grant *grants, size_t grant_capacity,
	uint8_t *grant_body_slots, size_t grant_body_bytes, size_t *grant_count)
{
	struct reffs_v4_retained_file_identity *staged_files = NULL;
	struct reffs_v4_store_obligation *staged_obligations = NULL;
	struct reffs_v4_store_grant *staged_grants = NULL;
	uint8_t *staged_bodies = NULL;
	size_t found_files = 0, found_obligations = 0, found_grants = 0;
	int ret;

	if (!file_count || !obligation_count || !grant_count ||
	    file_count == obligation_count || file_count == grant_count ||
	    obligation_count == grant_count || file_capacity > 65536 ||
	    obligation_capacity > 65536 || grant_capacity > 1024 ||
	    (file_capacity && !files) ||
	    (obligation_capacity && !obligations) ||
	    (grant_capacity && (!grants || !grant_body_slots)))
		return -EINVAL;
	if (grant_body_bytes < grant_capacity * REFFS_V4_ISSUED_LAYOUT_MAX_BODY)
		return -ENOSPC;
	const struct output_span spans[] = {
		{ files, file_capacity * sizeof(*files) },
		{ obligations, obligation_capacity * sizeof(*obligations) },
		{ grants, grant_capacity * sizeof(*grants) },
		{ grant_body_slots, grant_capacity ? grant_body_bytes : 0 },
		{ file_count, sizeof(*file_count) },
		{ obligation_count, sizeof(*obligation_count) },
		{ grant_count, sizeof(*grant_count) },
	};

	if (output_spans_conflict(spans, sizeof(spans) / sizeof(spans[0])))
		return -EINVAL;
	if (file_capacity)
		staged_files = calloc(file_capacity, sizeof(*staged_files));
	if (obligation_capacity)
		staged_obligations = calloc(obligation_capacity,
					    sizeof(*staged_obligations));
	if (grant_capacity) {
		staged_grants = calloc(grant_capacity, sizeof(*staged_grants));
		staged_bodies =
			calloc(grant_capacity, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	}
	if ((file_capacity && !staged_files) ||
	    (obligation_capacity && !staged_obligations) ||
	    (grant_capacity && (!staged_grants || !staged_bodies))) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = reffs_v4_store_cold_inventory(root, backend_path, state_path,
					    limits, staged_files, file_capacity,
					    &found_files, staged_obligations,
					    obligation_capacity,
					    &found_obligations);
	if (ret)
		goto out_free;
	ret = reffs_v4_store_grants_cold_inventory(
		root, backend_path, state_path, limits, staged_grants,
		grant_capacity, staged_bodies,
		grant_capacity * REFFS_V4_ISSUED_LAYOUT_MAX_BODY,
		&found_grants);
	if (ret)
		goto out_free;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out_free;
	if (found_files)
		memcpy(files, staged_files, found_files * sizeof(*files));
	if (found_obligations)
		memcpy(obligations, staged_obligations,
		       found_obligations * sizeof(*obligations));
	for (size_t i = 0; i < found_grants; i++) {
		uint8_t *slot =
			grant_body_slots + i * REFFS_V4_ISSUED_LAYOUT_MAX_BODY;

		memcpy(slot, staged_grants[i].grant.body,
		       staged_grants[i].grant.body_len);
		grants[i] = staged_grants[i];
		grants[i].grant.body = slot;
	}
	*file_count = found_files;
	*obligation_count = found_obligations;
	*grant_count = found_grants;
out_free:
	free(staged_bodies);
	free(staged_grants);
	free(staged_obligations);
	free(staged_files);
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

int reffs_v4_return_directory_publish_scope_file_offline(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, bool *linked)
{
	struct reffs_v4_retained_owner selected;
	int ret;

	if (linked)
		*linked = false;
	if (!root || !file || !file->manifest || !directory || !linked)
		return -EINVAL;
	ret = reffs_v4_retained_file_child_recheck(root, backend_path,
						   state_path, file);
	if (ret)
		return ret;
	selected.native = *root;
	selected.native.inode = file->inode;
	selected.manifest = file->manifest;
	ret = reffs_v4_return_directory_publish_scope(&selected, backend_path,
						      state_path, directory,
						      temp_name, linked);
	if (ret)
		return ret;
	return reffs_v4_retained_file_child_recheck(root, backend_path,
						    state_path, file);
}

int reffs_v4_return_directory_publish_grant_offline(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, const struct reffs_v4_issued_layout *grant,
	size_t max_entries, bool *linked)
{
	struct reffs_v4_issued_layout joined;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t expected[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	uint8_t actual[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	uint8_t body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	size_t expected_len, actual_len, found;
	bool *accepted = NULL;
	int ret;

	if (linked)
		*linked = false;
	if (!owner_valid(owner) || !backend_path || !state_path || !directory ||
	    !temp_name || !grant || !linked || !max_entries ||
	    max_entries > 1024 ||
	    memcmp(grant->store_id, owner->native.binding.store_id, 16) ||
	    memcmp(grant->super_id, owner->native.binding.super_id, 16) ||
	    memcmp(grant->file_id, owner->native.inode.file_id, 16) ||
	    grant->inode_no != owner->native.inode.inode_no)
		return -EINVAL;
	ret = reffs_v4_issued_layout_body_supported(grant);
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_encode(grant, expected, sizeof(expected),
					    &expected_len);
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_name(grant, grant_name,
					  sizeof(grant_name));
	if (ret)
		return ret;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	if (!names || !accepted) {
		ret = -ENOMEM;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(
		owner, backend_path, state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, names, accepted,
		max_entries, &found);
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_publish_at(directory->dirfd, temp_name,
						grant, linked);
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_read_at(directory->dirfd, grant_name,
					     grant->store_id, grant->super_id,
					     grant->file_id, grant->inode_no,
					     grant->grant_serial, &joined, body,
					     sizeof(body));
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_encode(&joined, actual, sizeof(actual),
					    &actual_len);
	if (ret)
		goto out;
	if (actual_len != expected_len ||
	    memcmp(expected, actual, actual_len)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(
		owner, backend_path, state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, names, accepted,
		max_entries, &found);
out:
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_publish_grant_joined_offline(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, const struct reffs_v4_issued_layout *grant,
	size_t max_entries, bool *linked)
{
	struct reffs_v4_retained_owner selected;
	int ret;

	if (linked)
		*linked = false;
	if (!root || !file || !file->manifest || !discovered || !directory ||
	    !linked)
		return -EINVAL;
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (ret)
		return ret;
	selected.native = *root;
	selected.native.inode = file->inode;
	selected.manifest = file->manifest;
	ret = reffs_v4_return_directory_publish_grant_offline(
		&selected, backend_path, state_path, directory, temp_name,
		grant, max_entries, linked);
	if (ret)
		return ret;
	return reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
}

int reffs_v4_return_directory_next_grant_serial_joined(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes, size_t max_grants, uint64_t *next_serial)
{
	struct reffs_v4_retained_owner selected;
	struct reffs_v4_issued_layout *grants = NULL;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	bool *accepted = NULL;
	uint8_t *bodies = NULL;
	size_t batches = 0, found = 0;
	uint64_t planned;
	int ret;

	if (!root || !file || !file->manifest || !discovered || !directory ||
	    !next_serial || !max_entries || max_entries > 1024 || !max_grants ||
	    max_grants > 1024)
		return -EINVAL;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	grants = calloc(max_grants, sizeof(*grants));
	bodies = calloc(max_grants, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	if (!names || !accepted || !grants || !bodies) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (ret)
		goto out_free;
	selected.native = *root;
	selected.native.inode = file->inode;
	selected.manifest = file->manifest;
	ret = reffs_v4_return_directory_inventory(
		&selected, backend_path, state_path, directory, max_entries,
		max_batch_bytes, names, accepted, max_entries, &batches);
	if (ret)
		goto out_free;
	ret = reffs_v4_issued_layout_scan_at(
		directory->dirfd, root->binding.store_id,
		root->binding.super_id, file->inode.file_id,
		file->inode.inode_no, grants, max_grants, bodies,
		max_grants * REFFS_V4_ISSUED_LAYOUT_MAX_BODY, &found);
	if (ret)
		goto out_free;
	if (found && grants[found - 1].grant_serial == UINT64_MAX) {
		ret = -EOVERFLOW;
		goto out_free;
	}
	planned = found ? grants[found - 1].grant_serial + 1 : 1;
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (!ret)
		*next_serial = planned;
out_free:
	free(bodies);
	free(grants);
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_accept_offline(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_prefix, const char *outcome_temp_name,
	const struct reffs_v4_ioerr_batch *proposed, const uint8_t *raw_body,
	size_t raw_body_len, size_t max_entries, size_t max_grants,
	struct reffs_v4_return_acceptance *acceptance, bool *batch_linked,
	bool *outcome_linked)
{
	struct reffs_v4_return_acceptance staged = { 0 };
	struct reffs_v4_ioerr_receipt receipts[32], recovered[32];
	struct reffs_v4_ioerr_batch candidate, joined;
	struct reffs_v4_return_scope scope;
	struct reffs_v4_issued_layout *grants = NULL;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	uint8_t seals[32 * 32], joined_seals[32 * 32];
	uint8_t *bodies = NULL;
	bool *accepted = NULL;
	size_t grant_count, found;
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	bool matched = false;
	int ret;

	if (batch_linked)
		*batch_linked = false;
	if (outcome_linked)
		*outcome_linked = false;
	if (!owner_valid(owner) || !backend_path || !state_path || !directory ||
	    !temp_prefix || !outcome_temp_name || !proposed || !raw_body ||
	    !raw_body_len || !acceptance || !batch_linked || !outcome_linked ||
	    !max_entries || max_entries > 1024 || !max_grants ||
	    max_grants > 32 || proposed->grant_serial ||
	    memcmp(proposed->store_id, owner->native.binding.store_id, 16) ||
	    memcmp(proposed->super_id, owner->native.binding.super_id, 16) ||
	    memcmp(proposed->file_id, owner->native.inode.file_id, 16) ||
	    proposed->inode_no != owner->native.inode.inode_no)
		return -EINVAL;
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		return ret;
	ret = reffs_v4_return_scope_read_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.binding.state_id,
		owner->native.inode.file_id, owner->native.inode.inode_no,
		&scope);
	if (ret)
		return ret;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	grants = calloc(max_grants, sizeof(*grants));
	bodies = calloc(max_grants, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	if (!names || !accepted || !grants || !bodies) {
		ret = -ENOMEM;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(
		owner, backend_path, state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, names, accepted,
		max_entries, &found);
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_scan_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.inode.file_id,
		owner->native.inode.inode_no, grants, max_grants, bodies,
		max_grants * REFFS_V4_ISSUED_LAYOUT_MAX_BODY, &grant_count);
	if (ret)
		goto out;
	candidate = *proposed;
	ret = reffs_v4_grant_return_prepare_stage_at(
		directory->dirfd, temp_prefix, grants, grant_count, raw_body,
		raw_body_len, &candidate, receipts, 32, seals, sizeof(seals),
		batch_linked);
	if (ret)
		goto out;
	ret = reffs_v4_ioerr_batch_name(&candidate, staged.batch_name,
					sizeof(staged.batch_name));
	if (ret)
		goto out;
	ret = reffs_v4_return_outcome_publish_at(
		directory->dirfd, outcome_temp_name, staged.batch_name,
		owner->native.binding.store_id, owner->native.binding.super_id,
		owner->native.inode.file_id, owner->native.inode.inode_no,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, outcome_linked);
	if (ret)
		goto out;
	ret = reffs_v4_return_outcome_name(staged.batch_name, outcome_name);
	if (ret)
		goto out;
	ret = reffs_v4_return_outcome_read_at(
		directory->dirfd, outcome_name, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.inode.file_id,
		owner->native.inode.inode_no,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, &joined, joined_seals,
		sizeof(joined_seals), recovered, 32);
	if (ret)
		goto out;
	if (joined.grant_serial != candidate.grant_serial ||
	    joined.receipt_count != candidate.receipt_count ||
	    memcmp(joined.raw_body_digest, candidate.raw_body_digest, 32) ||
	    memcmp(joined_seals, seals, candidate.receipt_count * 32)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(
		owner, backend_path, state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, names, accepted,
		max_entries, &found);
	if (ret)
		goto out;
	for (size_t i = 0; i < found; i++)
		if (!strcmp(names[i], staged.batch_name) && accepted[i])
			matched = true;
	if (!matched) {
		ret = -EBADMSG;
		goto out;
	}
	staged.grant_serial = candidate.grant_serial;
	staged.receipt_count = candidate.receipt_count;
	*acceptance = staged;
out:
	free(bodies);
	free(grants);
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_accept_joined_offline(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const struct reffs_v4_retained_file_child *file,
	const struct reffs_v4_return_child *discovered,
	const struct reffs_v4_return_directory *directory,
	const char *temp_prefix, const char *outcome_temp_name,
	const struct reffs_v4_ioerr_batch *proposed, const uint8_t *raw_body,
	size_t raw_body_len, size_t max_entries, size_t max_grants,
	struct reffs_v4_return_acceptance *acceptance, bool *batch_linked,
	bool *outcome_linked)
{
	struct reffs_v4_return_acceptance staged;
	struct reffs_v4_retained_owner selected;
	int ret;

	if (batch_linked)
		*batch_linked = false;
	if (outcome_linked)
		*outcome_linked = false;
	if (!root || !file || !file->manifest || !discovered || !directory ||
	    !acceptance || !batch_linked || !outcome_linked)
		return -EINVAL;
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (ret)
		return ret;
	selected.native = *root;
	selected.native.inode = file->inode;
	selected.manifest = file->manifest;
	ret = reffs_v4_return_directory_accept_offline(
		&selected, backend_path, state_path, directory, temp_prefix,
		outcome_temp_name, proposed, raw_body, raw_body_len,
		max_entries, max_grants, &staged, batch_linked, outcome_linked);
	if (ret)
		return ret;
	ret = reffs_v4_return_directory_recheck_joined(
		root, backend_path, state_path, file, discovered, directory);
	if (ret)
		return ret;
	*acceptance = staged;
	return 0;
}
