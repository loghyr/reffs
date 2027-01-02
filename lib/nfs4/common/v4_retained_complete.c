/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_retained_generation_file.h"
#include "reffs/filehandle_v2.h"
#include "reffs/root_identity.h"
#include "reffs/v4_filehandle_codec.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_retained_root_file.h"

#define INITIAL_MANIFEST_LEN \
	(REFFS_V4_RETAINED_MANIFEST_HEADER + REFFS_V4_RETAINED_MANIFEST_SEAL)

__attribute__((weak)) int reffs_v4_retained_file_sync_root(int dirfd)
{
	return fsync(dirfd);
}

static void close_partial_owner(struct reffs_v4_retained_owner *owner)
{
	reffs_v4_retained_manifest_free(owner->manifest);
	if (owner->native.state_dirfd >= 0)
		close(owner->native.state_dirfd);
	if (owner->native.backend_dirfd >= 0)
		close(owner->native.backend_dirfd);
	if (owner->native.root_dirfd >= 0)
		close(owner->native.root_dirfd);
}

static int file_child_name(uint64_t inode_no, const uint8_t file_id[16],
			   char name[REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN])
{
	static const char hex[] = "0123456789abcdef";
	uint8_t any = 0;

	if (!inode_no || !file_id || !name)
		return -EINVAL;
	memcpy(name, "file-", 5);
	for (unsigned int i = 0; i < 16; i++) {
		name[5 + i] = hex[(inode_no >> (60 - 4 * i)) & 15];
		name[22 + i * 2] = hex[file_id[i] >> 4];
		name[23 + i * 2] = hex[file_id[i] & 15];
		any |= file_id[i];
	}
	if (!any)
		return -EINVAL;
	name[21] = '-';
	name[54] = '\0';
	return 0;
}

static int lower_hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

static int file_child_identity(const char *name,
			       struct reffs_v4_retained_file_identity *identity)
{
	struct reffs_v4_retained_file_identity parsed = { 0 };
	char canonical[REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN];
	int digit, ret;

	if (!name || !identity ||
	    strnlen(name, REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN) !=
		    REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN - 1 ||
	    strncmp(name, "file-", 5) || name[21] != '-')
		return -EBADMSG;
	for (unsigned int i = 0; i < 16; i++) {
		digit = lower_hex_digit(name[5 + i]);
		if (digit < 0)
			return -EBADMSG;
		parsed.inode_no = (parsed.inode_no << 4) | (unsigned int)digit;
	}
	for (unsigned int i = 0; i < 16; i++) {
		int high = lower_hex_digit(name[22 + 2 * i]);
		int low = lower_hex_digit(name[23 + 2 * i]);

		if (high < 0 || low < 0)
			return -EBADMSG;
		parsed.file_id[i] = (high << 4) | low;
	}
	ret = file_child_name(parsed.inode_no, parsed.file_id, canonical);
	if (ret || strcmp(name, canonical))
		return -EBADMSG;
	memcpy(parsed.name, canonical, sizeof(canonical));
	*identity = parsed;
	return 0;
}

int reffs_v4_retained_file_child_recheck(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_retained_file_child *child)
{
	char expected[REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN];
	struct stat selected, held;
	int ret;

	if (!root || !child || child->dirfd < 0 || !child->manifest)
		return -EINVAL;
	ret = file_child_name(child->inode.inode_no, child->inode.file_id,
			      expected);
	if (ret)
		return ret;
	if (memcmp(child->name, expected, sizeof(expected)))
		return -EXDEV;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		return ret;
	if (fstatat(root->state_dirfd, expected, &selected,
		    AT_SYMLINK_NOFOLLOW) ||
	    fstat(child->dirfd, &held))
		return -errno;
	if (!S_ISDIR(selected.st_mode) || !S_ISDIR(held.st_mode) ||
	    selected.st_dev != held.st_dev || selected.st_ino != held.st_ino)
		return -EXDEV;
	return 0;
}

int reffs_v4_retained_file_child_open(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, uint64_t inode_no, const uint8_t file_id[16],
	uint32_t max_rows, struct reffs_v4_retained_file_child *child)
{
	struct reffs_v4_retained_file_child opened = { .dirfd = -1 };
	struct reffs_v4_native_binding binding;
	int ret;

	if (!root || !child || !backend_path || !state_path ||
	    root->root_dirfd < 0 || root->state_dirfd < 0 ||
	    root->binding.phase != REFFS_V4_NATIVE_ENABLED)
		return -EINVAL;
	ret = file_child_name(inode_no, file_id, opened.name);
	if (ret)
		return ret;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		return ret;
	opened.dirfd = openat(root->state_dirfd, opened.name,
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (opened.dirfd < 0)
		return -errno;
	ret = reffs_v4_retained_complete_inspect_held_at(
		backend_path, root->root_dirfd, root->state_dirfd, opened.dirfd,
		"inode", inode_no, max_rows, &binding, &opened.inode,
		&opened.manifest);
	if (ret)
		goto out;
	if (memcmp(binding.store_id, root->binding.store_id, 16) ||
	    memcmp(binding.super_id, root->binding.super_id, 16) ||
	    memcmp(binding.state_id, root->binding.state_id, 16) ||
	    memcmp(opened.inode.file_id, file_id, 16)) {
		ret = -EXDEV;
		goto out;
	}
	ret = reffs_v4_retained_file_child_recheck(root, backend_path,
						   state_path, &opened);
	if (ret)
		goto out;
	*child = opened;
	return 0;
out:
	reffs_v4_retained_manifest_free(opened.manifest);
	close(opened.dirfd);
	return ret;
}

int reffs_v4_retained_file_child_open_handle(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, const uint8_t *handle_bytes, size_t handle_len,
	uint32_t max_rows, struct reffs_v4_retained_file_child *child)
{
	struct reffs_v4_filehandle handle;
	int ret;

	if (!root || !child)
		return -EINVAL;
	ret = reffs_v4_filehandle_decode(handle_bytes, handle_len, &handle);
	if (ret)
		return ret;
	if (handle.sb_id != 1 ||
	    memcmp(handle.filesystem_id, root->binding.super_id, 16))
		return -EBADMSG;
	return reffs_v4_retained_file_child_open(root, backend_path, state_path,
						 handle.inode_no,
						 handle.file_id, max_rows,
						 child);
}

int reffs_v4_retained_file_child_close(
	struct reffs_v4_retained_file_child *child)
{
	int ret;

	if (!child || child->dirfd < 0 || !child->manifest)
		return -EINVAL;
	reffs_v4_retained_manifest_free(child->manifest);
	child->manifest = NULL;
	ret = close(child->dirfd) ? -errno : 0;
	child->dirfd = -1;
	return ret;
}

static int compare_file_identity(const void *left, const void *right)
{
	const struct reffs_v4_retained_file_identity *a = left, *b = right;

	return strcmp(a->name, b->name);
}

static int compare_file_birth(const void *left, const void *right)
{
	const struct reffs_v4_retained_file_identity *a = left, *b = right;

	return memcmp(a->file_id, b->file_id, sizeof(a->file_id));
}

static int compare_file_inode(const void *left, const void *right)
{
	const struct reffs_v4_retained_file_identity *a = left, *b = right;

	return (a->inode_no > b->inode_no) - (a->inode_no < b->inode_no);
}

int reffs_v4_retained_file_discover_store(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path, size_t max_entries, uint32_t max_rows,
	struct reffs_v4_retained_file_identity *out, size_t capacity,
	size_t *count)
{
	struct reffs_v4_retained_file_identity *staged = NULL;
	struct dirent *entry;
	DIR *directory;
	size_t entries = 0, found = 0;
	int fd, ret;

	if (!root || root->root_dirfd < 0 || root->state_dirfd < 0 ||
	    root->binding.phase != REFFS_V4_NATIVE_ENABLED || !backend_path ||
	    !state_path || !count || max_entries > 65536 ||
	    max_rows > REFFS_V4_RETAINED_MAX_ROWS || capacity > 65536 ||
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
		struct reffs_v4_retained_file_child child;
		struct reffs_v4_retained_file_identity identity;
		int close_ret;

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
		if (!strcmp(entry->d_name, "inode") ||
		    !strcmp(entry->d_name, "CURRENT") ||
		    !strncmp(entry->d_name, "manifest-", 9) ||
		    !strncmp(entry->d_name, "generation-", 11)) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (strncmp(entry->d_name, "file-", 5))
			continue;
		ret = file_child_identity(entry->d_name, &identity);
		if (ret)
			break;
		if (found == capacity) {
			ret = -ENOSPC;
			break;
		}
		ret = reffs_v4_retained_file_child_open(
			root, backend_path, state_path, identity.inode_no,
			identity.file_id, max_rows, &child);
		if (ret)
			break;
		memcpy(identity.manifest_id, child.manifest->manifest_id,
		       sizeof(identity.manifest_id));
		identity.manifest_sequence = child.manifest->sequence;
		identity.high_water = child.manifest->high_water;
		identity.nominal_stride = child.manifest->nominal_stride;
		identity.checksum_algorithm =
			child.manifest->checksum_algorithm;
		close_ret = reffs_v4_retained_file_child_close(&child);
		if (close_ret) {
			ret = close_ret;
			break;
		}
		staged[found++] = identity;
	}
	if (closedir(directory) && !ret)
		ret = -errno;
	if (ret)
		goto out;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		goto out;
	if (found > 1) {
		qsort(staged, found, sizeof(*staged), compare_file_birth);
		for (size_t i = 1; i < found; i++) {
			if (!memcmp(staged[i - 1].file_id, staged[i].file_id,
				    sizeof(staged[i].file_id))) {
				ret = -EBADMSG;
				goto out;
			}
		}
		qsort(staged, found, sizeof(*staged), compare_file_inode);
		for (size_t i = 1; i < found; i++) {
			if (staged[i - 1].inode_no == staged[i].inode_no) {
				ret = -EBADMSG;
				goto out;
			}
		}
		qsort(staged, found, sizeof(*staged), compare_file_identity);
	}
	if (found)
		memcpy(out, staged, found * sizeof(*out));
	*count = found;
out:
	free(staged);
	return ret;
}

int reffs_v4_retained_file_child_publish_empty_offline(
	const struct reffs_v4_native_root_owner *root, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_inode_record *preparing_inode,
	const struct reffs_v4_retained_manifest *manifest,
	bool *created_visible, struct reffs_v4_retained_file_child *child)
{
	uint8_t manifest_bytes[INITIAL_MANIFEST_LEN];
	char name[REFFS_V4_RETAINED_FILE_CHILD_NAME_LEN];
	struct stat selected, held;
	size_t manifest_length = 0;
	bool linked, manifest_linked, current_linked, renamed;
	int fd = -1, ret;

	if (created_visible)
		*created_visible = false;
	if (!root || root->state_dirfd < 0 || root->root_dirfd < 0 ||
	    root->binding.phase != REFFS_V4_NATIVE_ENABLED || !backend_path ||
	    !state_path || !preparing_inode || !manifest || !created_visible ||
	    !child || preparing_inode->phase != REFFS_V4_INODE_PREPARING ||
	    manifest->count || manifest->high_water ||
	    memcmp(preparing_inode->store_id, root->binding.store_id, 16) ||
	    memcmp(preparing_inode->super_id, root->binding.super_id, 16) ||
	    memcmp(manifest->store_id, preparing_inode->store_id, 16) ||
	    memcmp(manifest->super_id, preparing_inode->super_id, 16) ||
	    memcmp(manifest->file_id, preparing_inode->file_id, 16) ||
	    manifest->inode_no != preparing_inode->inode_no)
		return -EINVAL;
	ret = file_child_name(preparing_inode->inode_no,
			      preparing_inode->file_id, name);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_encode(manifest, manifest_bytes,
						sizeof(manifest_bytes),
						&manifest_length);
	if (ret)
		return ret;
	if (manifest_length != sizeof(manifest_bytes))
		return -EBADMSG;
	ret = reffs_v4_native_root_owner_recheck(root, backend_path,
						 state_path);
	if (ret)
		return ret;
	if (fstatat(root->state_dirfd, "inode", &selected,
		    AT_SYMLINK_NOFOLLOW) == 0)
		return -EOPNOTSUPP;
	if (errno != ENOENT)
		return -errno;
	if (fstatat(root->state_dirfd, "CURRENT", &selected,
		    AT_SYMLINK_NOFOLLOW) == 0)
		return -EOPNOTSUPP;
	if (errno != ENOENT)
		return -errno;
	if (mkdirat(root->state_dirfd, name, 0700))
		return -errno;
	*created_visible = true;
	if (reffs_v4_retained_file_sync_root(root->state_dirfd))
		return -errno;
	fd = openat(root->state_dirfd, name,
		    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &held) ||
	    fstatat(root->state_dirfd, name, &selected, AT_SYMLINK_NOFOLLOW)) {
		ret = -errno;
		goto out;
	}
	if (!S_ISDIR(selected.st_mode) || held.st_dev != selected.st_dev ||
	    held.st_ino != selected.st_ino) {
		ret = -EXDEV;
		goto out;
	}
	ret = reffs_v4_inode_publish_preparing_at(
		fd, ".v4-inode-preparing", "inode", preparing_inode, &linked);
	if (ret)
		goto out;
	ret = reffs_v4_retained_root_publish_initial_at(
		fd, "inode", ".v4-manifest-initial", ".v4-current-initial",
		root->binding.store_id, root->binding.super_id,
		preparing_inode->inode_no, manifest_bytes, manifest_length,
		&manifest_linked, &current_linked);
	if (ret)
		goto out;
	ret = reffs_v4_inode_enable_empty_at(
		fd, ".v4-inode-enabled", "inode", root->binding.store_id,
		root->binding.super_id, preparing_inode->inode_no, 0, &renamed);
out:
	if (close(fd) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_retained_file_child_open(root, backend_path, state_path,
						 preparing_inode->inode_no,
						 preparing_inode->file_id, 0,
						 child);
}

int reffs_v4_retained_owner_open(const char *backend_path,
				 const char *state_path, const char *inode_name,
				 uint64_t inode_no, uint32_t max_rows,
				 struct reffs_v4_retained_owner *owner)
{
	struct reffs_v4_retained_owner held = {
		.native = {
			.backend_dirfd = -1, .root_dirfd = -1,
			.state_dirfd = -1,
		},
	};
	uuid_t store_id, super_id;
	int ret;

	if (!backend_path || !*backend_path || !state_path || !*state_path ||
	    !inode_name || !*inode_name || !inode_no || !owner ||
	    max_rows > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	ret = reffs_root_identity_hold_v2_offline(
		backend_path, store_id, super_id, &held.native.root_dirfd);
	if (ret)
		return ret;
	held.native.backend_dirfd = open(
		backend_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (held.native.backend_dirfd < 0) {
		ret = -errno;
		goto out;
	}
	held.native.state_dirfd = open(
		state_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (held.native.state_dirfd < 0) {
		ret = -errno;
		goto out;
	}
	ret = reffs_v4_native_root_owner_recheck(&held.native, backend_path,
						 state_path);
	if (ret)
		goto out;
	ret = reffs_v4_retained_complete_inspect_held_at(
		backend_path, held.native.root_dirfd, held.native.state_dirfd,
		held.native.state_dirfd, inode_name, inode_no, max_rows,
		&held.native.binding, &held.native.inode, &held.manifest);
	if (ret)
		goto out;
	if (memcmp(held.native.binding.store_id, store_id, 16) ||
	    memcmp(held.native.binding.super_id, super_id, 16)) {
		ret = -EXDEV;
		goto out;
	}
	ret = reffs_v4_native_root_owner_recheck(&held.native, backend_path,
						 state_path);
	if (ret)
		goto out;
	*owner = held;
	return 0;
out:
	close_partial_owner(&held);
	return ret;
}

int reffs_v4_retained_owner_close(struct reffs_v4_retained_owner *owner)
{
	if (!owner || !owner->manifest || owner->native.backend_dirfd < 0 ||
	    owner->native.root_dirfd < 0 || owner->native.state_dirfd < 0)
		return -EINVAL;
	reffs_v4_retained_manifest_free(owner->manifest);
	owner->manifest = NULL;
	return reffs_v4_native_root_owner_close(&owner->native);
}

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static const struct reffs_v4_retained_row *
find_row(const struct reffs_v4_retained_manifest *manifest, uint64_t index)
{
	uint32_t left = 0, right = manifest->count;

	while (left < right) {
		uint32_t mid = left + (right - left) / 2;

		if (manifest->rows[mid].index < index)
			left = mid + 1;
		else
			right = mid;
	}
	return left < manifest->count && manifest->rows[left].index == index ?
		       &manifest->rows[left] :
		       NULL;
}

static void read_batch_discard(struct reffs_v4_read_entry_plan *entries,
			       uint8_t **owned, uint32_t count)
{
	if (owned)
		for (uint32_t i = 0; i < count; i++)
			free(owned[i]);
	free(owned);
	free(entries);
}

void reffs_v4_retained_read_batch_free(
	struct reffs_v4_retained_read_batch *batch)
{
	if (!batch)
		return;
	read_batch_discard(batch->entries, batch->owned_bytes,
			   batch->prefix.count);
	memset(batch, 0, sizeof(*batch));
}

int reffs_v4_retained_read_batch_at(const struct reffs_v4_retained_owner *owner,
				    const char *backend_path,
				    const char *state_path, uint64_t offset,
				    uint32_t requested_count,
				    uint64_t empty_response_bytes,
				    uint64_t response_limit,
				    struct reffs_v4_retained_read_batch *result)
{
	struct reffs_v4_read_entry_plan *entries = NULL;
	struct reffs_v4_retained_read_batch staged = { 0 };
	struct reffs_v4_read_prefix_plan prefix;
	const struct reffs_v4_retained_manifest *manifest;
	uint8_t **owned = NULL;
	uint64_t remaining;
	uint32_t available, retained = 0;
	int ret;

	if (!owner || !owner->manifest || !backend_path || !state_path ||
	    !result || owner->native.state_dirfd < 0 ||
	    owner->native.root_dirfd < 0 ||
	    owner->native.binding.phase != REFFS_V4_NATIVE_ENABLED ||
	    owner->native.inode.phase != REFFS_V4_INODE_ENABLED ||
	    requested_count > CHUNK_MAX_CHUNKS_PER_OP)
		return -EINVAL;
	manifest = owner->manifest;
	if (manifest->count > REFFS_V4_RETAINED_MAX_ROWS ||
	    manifest->high_water > REFFS_V4_RETAINED_MAX_ROWS ||
	    !manifest->nominal_stride ||
	    manifest->nominal_stride > CHUNK_MAX_PAYLOAD_BYTES)
		return -EINVAL;
	if (memcmp(manifest->store_id, owner->native.binding.store_id, 16) ||
	    memcmp(manifest->super_id, owner->native.binding.super_id, 16) ||
	    memcmp(manifest->store_id, owner->native.inode.store_id, 16) ||
	    memcmp(manifest->super_id, owner->native.inode.super_id, 16) ||
	    memcmp(manifest->file_id, owner->native.inode.file_id, 16) ||
	    manifest->inode_no != owner->native.inode.inode_no)
		return -EBADMSG;
	ret = reffs_v4_native_root_owner_recheck(&owner->native, backend_path,
						 state_path);
	if (ret)
		return ret;
	ret = reffs_v4_checksum_plan_read_prefix(
		NULL, 0, offset, requested_count, manifest->high_water,
		manifest->checksum_algorithm, empty_response_bytes,
		response_limit, &prefix);
	if (ret)
		return ret;
	if (prefix.status != NFS4_OK || !requested_count ||
	    offset >= manifest->high_water) {
		ret = reffs_v4_native_root_owner_recheck(
			&owner->native, backend_path, state_path);
		if (ret)
			return ret;
		staged.prefix = prefix;
		*result = staged;
		return 0;
	}
	remaining = offset < manifest->high_water ?
			    manifest->high_water - offset :
			    0;
	available = remaining < requested_count ? (uint32_t)remaining :
						  requested_count;
	if (available) {
		entries = calloc(available, sizeof(*entries));
		owned = calloc(available, sizeof(*owned));
		if (!entries || !owned) {
			ret = -ENOMEM;
			goto out;
		}
	}
	for (uint32_t i = 0; i < available; i++) {
		const struct reffs_v4_retained_row *row =
			find_row(manifest, offset + i);
		uint8_t *bytes = NULL;

		if (row && nonzero_id(row->visible_id)) {
			struct reffs_v4_retained_generation generation;
			chunk_guard4 current = {
				.cg_gen_id = row->guard_generation,
				.cg_client_id = row->guard_writer,
			};
			size_t length = 0;

			ret = reffs_v4_retained_generation_read_join_at(
				owner->native.state_dirfd, manifest, offset + i,
				REFFS_V4_RETAINED_VISIBLE, &bytes, &length,
				&generation);
			if (ret)
				goto out;
			ret = reffs_v4_checksum_plan_read_generation(
				&generation, &current,
				manifest->checksum_algorithm, &entries[i]);
		} else {
			/* This provisional format has no rule proving whether a
			 * predecessor-only row is globally visible. Do not turn an
			 * ambiguous retained object into a successful hole. */
			if (row && nonzero_id(row->predecessor_id)) {
				ret = -EOPNOTSUPP;
				goto out;
			}
			bytes = malloc(manifest->nominal_stride);
			if (!bytes) {
				ret = -ENOMEM;
				goto out;
			}
			ret = reffs_v4_checksum_plan_read_hole(
				manifest->nominal_stride,
				manifest->checksum_algorithm, bytes,
				manifest->nominal_stride, &entries[i]);
		}
		if (ret) {
			free(bytes);
			goto out;
		}
		owned[i] = bytes;
		retained = i + 1;
		ret = reffs_v4_checksum_plan_read_prefix(
			entries, retained, offset, requested_count,
			manifest->high_water, manifest->checksum_algorithm,
			empty_response_bytes, response_limit, &prefix);
		if (ret)
			goto out;
		if (prefix.count != retained) {
			free(owned[i]);
			owned[i] = NULL;
			retained = prefix.count;
			break;
		}
	}
	ret = reffs_v4_native_root_owner_recheck(&owner->native, backend_path,
						 state_path);
	if (ret)
		goto out;
	if (prefix.status != NFS4_OK) {
		read_batch_discard(entries, owned, retained);
		entries = NULL;
		owned = NULL;
	}
	staged.prefix = prefix;
	staged.entries = entries;
	staged.owned_bytes = owned;
	*result = staged;
	return 0;
out:
	read_batch_discard(entries, owned, retained);
	return ret;
}

struct retained_owner_key {
	uint64_t cohort;
	uint32_t client;
	uint32_t id;
};

static int compare_owner_keys(const void *a, const void *b)
{
	const struct retained_owner_key *left = a, *right = b;

	if (left->cohort != right->cohort)
		return left->cohort < right->cohort ? -1 : 1;
	if (left->client != right->client)
		return left->client < right->client ? -1 : 1;
	if (left->id != right->id)
		return left->id < right->id ? -1 : 1;
	return 0;
}

static int check_references(int dirfd,
			    const struct reffs_v4_retained_manifest *manifest)
{
	struct retained_owner_key *owners;
	size_t count = 0, capacity;
	int ret = 0;

	if (manifest->count > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	capacity = (size_t)manifest->count * 3;
	owners = capacity ? calloc(capacity, sizeof(*owners)) : NULL;
	if (capacity && !owners)
		return -ENOMEM;
	for (uint32_t i = 0; i < manifest->count; i++) {
		const struct reffs_v4_retained_row *row = &manifest->rows[i];
		const uint8_t *ids[] = { row->visible_id, row->successor_id,
					 row->predecessor_id };

		for (unsigned int role = 0; role < 3; role++) {
			struct reffs_v4_retained_generation decoded;
			uint8_t *bytes = NULL;
			size_t length = 0;
			if (!nonzero_id(ids[role]))
				continue;
			ret = reffs_v4_retained_generation_read_join_at(
				dirfd, manifest, row->index,
				(enum reffs_v4_retained_generation_role)role,
				&bytes, &length, &decoded);
			free(bytes);
			if (ret) {
				ret = ret == -ENOENT ? -EBADMSG : ret;
				goto out;
			}
			/* A pending successor owns the current CAS guard; the
			 * retained visible and predecessor objects may be older. */
			if ((role == REFFS_V4_RETAINED_SUCCESSOR ||
			     (role == REFFS_V4_RETAINED_VISIBLE &&
			      !nonzero_id(row->successor_id))) &&
			    (row->guard_never_written ||
			     decoded.guard_gen != row->guard_generation ||
			     decoded.guard_client != row->guard_writer ||
			     decoded.guard_client != decoded.owner_client)) {
				ret = -EBADMSG;
				goto out;
			}
			owners[count++] = (struct retained_owner_key){
				.cohort = decoded.owner_cohort,
				.client = decoded.owner_client,
				.id = decoded.owner_id,
			};
		}
	}
	if (count > 1)
		qsort(owners, count, sizeof(*owners), compare_owner_keys);
	for (size_t i = 1; i < count; i++) {
		if (!compare_owner_keys(&owners[i - 1], &owners[i])) {
			ret = -EBADMSG;
			break;
		}
	}
out:
	free(owners);
	return ret;
}

int reffs_v4_retained_candidate_references_check_at(
	int dirfd, const struct reffs_v4_inode_record *inode,
	const uint8_t *candidate_current, size_t current_length,
	const uint8_t *candidate_manifest, size_t manifest_length,
	uint32_t max_rows)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	int ret;

	if (dirfd < 0 || !inode || inode->phase != REFFS_V4_INODE_ENABLED ||
	    !candidate_current || !candidate_manifest ||
	    max_rows > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	ret = reffs_v4_retained_root_join(inode, candidate_current,
					  current_length, candidate_manifest,
					  manifest_length, max_rows, &manifest);
	if (ret)
		return ret;
	ret = check_references(dirfd, manifest);
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}

static int check_pending_write_transitions(
	int dirfd, const struct reffs_v4_retained_manifest *prior,
	const struct reffs_v4_retained_manifest *next,
	const struct reffs_v4_retained_write_stage_inputs *inputs)
{
	const uint8_t empty_id[16] = { 0 };

	if (!inputs->writer_client_id ||
	    (!inputs->guard_check && (inputs->expected_guard_generation ||
				      inputs->expected_guard_writer)))
		return -EINVAL;
	for (uint32_t i = 0; i < inputs->changed_count; i++) {
		const struct reffs_v4_retained_row *old =
			find_row(prior, inputs->changed_indices[i]);
		const struct reffs_v4_retained_row *row =
			find_row(next, inputs->changed_indices[i]);
		const chunk_owner4 *owner = &inputs->owners[i];
		const uint8_t *prior_visible = old ? old->visible_id : empty_id;
		struct reffs_v4_retained_generation generation;
		uint32_t old_gen = 0, old_writer = 0, assigned = 0;
		uint8_t *bytes = NULL;
		size_t length = 0;
		int ret;

		if (!row)
			return -EBADMSG;
		if (owner->co_client_id != inputs->writer_client_id)
			return -EINVAL;
		if (old && old->successor_phase)
			return -EOPNOTSUPP;
		if (old && old->guard_never_written &&
		    (old->guard_generation || old->guard_writer))
			return -EBADMSG;
		if (old && !old->guard_never_written) {
			old_gen = old->guard_generation;
			old_writer = old->guard_writer;
			if (old_gen == UINT32_MAX)
				return -EOVERFLOW;
			assigned = old_gen + 1;
		}
		if (inputs->guard_check &&
		    (inputs->expected_guard_generation != old_gen ||
		     inputs->expected_guard_writer != old_writer))
			return -EAGAIN;
		if (row->visible_phase != (old ? old->visible_phase : 0) ||
		    memcmp(row->visible_id, prior_visible, 16) ||
		    (old &&
		     memcmp(row->predecessor_id, old->predecessor_id, 16)) ||
		    (!old && nonzero_id(row->predecessor_id)) ||
		    row->successor_phase != 1 || row->guard_never_written ||
		    row->guard_generation != assigned ||
		    row->guard_writer != inputs->writer_client_id)
			return -EBADMSG;
		ret = reffs_v4_retained_generation_read_join_at(
			dirfd, next, row->index, REFFS_V4_RETAINED_SUCCESSOR,
			&bytes, &length, &generation);
		if (ret)
			return ret == -ENOENT ? -EBADMSG : ret;
		ret = memcmp(generation.predecessor_id, prior_visible, 16) ||
				      generation.owner_cohort !=
					      owner->co_cohort_id ||
				      generation.owner_client !=
					      owner->co_client_id ||
				      generation.owner_id != owner->co_id ?
			      -EBADMSG :
			      0;
		free(bytes);
		if (ret)
			return ret;
	}
	return 0;
}

int reffs_v4_retained_write_manifest_stage_checked_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *prior = NULL, *next = NULL;
	struct reffs_v4_inode_record inode;
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (manifest_linked)
		*manifest_linked = false;
	if (!inputs || !manifest_linked || !planned_current ||
	    inputs->dirfd < 0 || !inputs->inode_name ||
	    !inputs->manifest_temp_name || !inputs->store_id ||
	    !inputs->super_id || !inputs->inode_no || !inputs->old_current ||
	    !inputs->old_manifest || !inputs->successor_manifest ||
	    !inputs->changed_indices || !inputs->owners ||
	    !inputs->changed_count ||
	    inputs->max_rows > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	ret = reffs_v4_inode_read_at(inputs->dirfd, inputs->inode_name,
				     inputs->store_id, inputs->super_id,
				     inputs->inode_no, &inode);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_ENABLED)
		return -EALREADY;
	ret = reffs_v4_retained_write_current_plan(
		&inode, inputs->old_current, inputs->old_current_length,
		inputs->old_manifest, inputs->old_manifest_length,
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows, inputs->changed_indices,
		inputs->changed_count, staged);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(inputs->old_manifest,
						inputs->old_manifest_length,
						inputs->max_rows, &prior);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows, &next);
	if (ret)
		goto out;
	ret = check_pending_write_transitions(inputs->dirfd, prior, next,
					      inputs);
	if (ret)
		goto out;
	ret = reffs_v4_retained_candidate_references_check_at(
		inputs->dirfd, &inode, staged, sizeof(staged),
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows);
	if (ret)
		goto out;
	ret = reffs_v4_retained_write_manifest_stage_at(
		inputs->dirfd, inputs->inode_name, inputs->manifest_temp_name,
		inputs->store_id, inputs->super_id, inputs->inode_no,
		inputs->old_current, inputs->old_current_length,
		inputs->old_manifest, inputs->old_manifest_length,
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows, inputs->changed_indices,
		inputs->changed_count, manifest_linked, staged);
	if (ret)
		goto out;
	ret = reffs_v4_retained_candidate_references_check_at(
		inputs->dirfd, &inode, staged, sizeof(staged),
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows);
	if (!ret)
		memcpy(planned_current, staged, sizeof(staged));
out:
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(prior);
	return ret;
}

int reffs_v4_retained_write_select_checked_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	const char *current_temp_name, bool *manifest_linked,
	bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *prior = NULL, *next = NULL;
	struct reffs_v4_retained_manifest *selected = NULL;
	struct reffs_v4_inode_record inode, selected_inode;
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t staged_again[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (manifest_linked)
		*manifest_linked = false;
	if (selection_visible)
		*selection_visible = false;
	if (!inputs || !manifest_linked || !selection_visible ||
	    manifest_linked == selection_visible || !selected_current ||
	    !current_temp_name || inputs->dirfd < 0 || !inputs->inode_name ||
	    !inputs->store_id || !inputs->super_id || !inputs->inode_no ||
	    !inputs->old_current || !inputs->old_manifest ||
	    !inputs->successor_manifest || !inputs->changed_indices ||
	    !inputs->owners || !inputs->changed_count ||
	    inputs->max_rows > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	ret = reffs_v4_inode_read_at(inputs->dirfd, inputs->inode_name,
				     inputs->store_id, inputs->super_id,
				     inputs->inode_no, &inode);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_ENABLED)
		return -EALREADY;
	ret = reffs_v4_retained_write_current_plan(
		&inode, inputs->old_current, inputs->old_current_length,
		inputs->old_manifest, inputs->old_manifest_length,
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows, inputs->changed_indices,
		inputs->changed_count, staged);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(inputs->old_manifest,
						inputs->old_manifest_length,
						inputs->max_rows, &prior);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows, &next);
	if (ret)
		goto out;
	ret = check_pending_write_transitions(inputs->dirfd, prior, next,
					      inputs);
	if (ret)
		goto out;
	ret = reffs_v4_retained_candidate_references_check_at(
		inputs->dirfd, &inode, staged, sizeof(staged),
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows);
	if (ret)
		goto out;
	ret = reffs_v4_retained_root_select_at(
		inputs->dirfd, inputs->inode_name, inputs->store_id,
		inputs->super_id, inputs->inode_no, inputs->max_rows,
		&selected_inode, &selected);
	if (ret)
		goto out;
	if (!memcmp(selected->manifest_id, next->manifest_id, 16) &&
	    selected->sequence == next->sequence) {
		/* The low-level publisher verifies exact selected bytes and syncs. */
		ret = reffs_v4_retained_write_current_replace_at(
			inputs->dirfd, current_temp_name, inputs->old_current,
			staged, inputs->successor_manifest,
			inputs->successor_manifest_length, selection_visible);
		goto post_select;
	}
	if (memcmp(selected->manifest_id, prior->manifest_id, 16) ||
	    selected->sequence != prior->sequence) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_retained_write_manifest_stage_checked_at(
		inputs, manifest_linked, staged_again);
	if (ret)
		goto out;
	if (memcmp(staged, staged_again, sizeof(staged))) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_retained_write_current_replace_at(
		inputs->dirfd, current_temp_name, inputs->old_current, staged,
		inputs->successor_manifest, inputs->successor_manifest_length,
		selection_visible);
post_select:
	if (!ret)
		ret = reffs_v4_retained_candidate_references_check_at(
			inputs->dirfd, &inode, staged, sizeof(staged),
			inputs->successor_manifest,
			inputs->successor_manifest_length, inputs->max_rows);
out:
	if (!ret)
		memcpy(selected_current, staged, sizeof(staged));
	reffs_v4_retained_manifest_free(selected);
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(prior);
	return ret;
}

int reffs_v4_retained_write_select_request_checked_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	const CHUNK_WRITE4args *request, const char *current_temp_name,
	bool *manifest_linked, bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *next = NULL;
	struct reffs_v4_write_request_check checked;
	int ret;

	if (manifest_linked)
		*manifest_linked = false;
	if (selection_visible)
		*selection_visible = false;
	if (!inputs || !request || !manifest_linked || !selection_visible ||
	    manifest_linked == selection_visible || !selected_current ||
	    !current_temp_name || inputs->dirfd < 0 ||
	    !inputs->successor_manifest || !inputs->changed_indices ||
	    !inputs->owners || !inputs->changed_count ||
	    inputs->changed_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    inputs->writer_client_id != request->cwa_client_id ||
	    inputs->guard_check != (request->cwa_guard.cwg_check == TRUE) ||
	    (inputs->guard_check &&
	     (inputs->expected_guard_generation !=
		      request->cwa_guard.write_chunk_guard4_u.cwg_guard
			      .cg_gen_id ||
	      inputs->expected_guard_writer !=
		      request->cwa_guard.write_chunk_guard4_u.cwg_guard
			      .cg_client_id)))
		return -EINVAL;
	ret = reffs_v4_retained_manifest_decode(
		inputs->successor_manifest, inputs->successor_manifest_length,
		inputs->max_rows, &next);
	if (ret)
		return ret;
	if (next->nominal_stride != request->cwa_chunk_size) {
		reffs_v4_retained_manifest_free(next);
		return -EINVAL;
	}
	ret = reffs_v4_checksum_write_request_check(
		request, next->checksum_algorithm, &checked);
	if (ret) {
		reffs_v4_retained_manifest_free(next);
		return ret;
	}
	for (uint32_t i = 0; i < inputs->changed_count; i++) {
		struct reffs_v4_retained_generation generation;
		uint8_t *bytes = NULL;
		size_t length = 0;
		uint64_t index = inputs->changed_indices[i];
		uint64_t position;
		chunk_guard4 assigned;

		if (index < request->cwa_offset ||
		    index - request->cwa_offset > UINT32_MAX) {
			ret = -EINVAL;
			break;
		}
		position = index - request->cwa_offset;
		ret = reffs_v4_retained_generation_read_join_at(
			inputs->dirfd, next, index, REFFS_V4_RETAINED_SUCCESSOR,
			&bytes, &length, &generation);
		if (ret)
			break;
		assigned = (chunk_guard4){
			.cg_gen_id = generation.guard_gen,
			.cg_client_id = generation.guard_client,
		};
		ret = reffs_v4_checksum_write_generation_match_checked(
			&checked, (uint32_t)position, &assigned, &generation);
		free(bytes);
		if (ret)
			break;
	}
	reffs_v4_retained_manifest_free(next);
	if (ret)
		return ret;
	return reffs_v4_retained_write_select_checked_at(
		inputs, current_temp_name, manifest_linked, selection_visible,
		selected_current);
}

static int write_result_checksum_statuses_check(
	const CHUNK_WRITE4args *request,
	const struct reffs_v4_write_result_entry *entries, uint32_t count,
	uint32_t algorithm)
{
	struct reffs_v4_write_request_check checked;
	int ret;

	ret = reffs_v4_checksum_write_request_check(request, algorithm,
						    &checked);
	if (ret)
		return ret;
	if (checked.count != count)
		return -EINVAL;
	if (!request->cwa_checksums.cwa_checksums_len)
		return 0;
	for (uint32_t i = 0; i < count; i++) {
		const checksum4 *checksum =
			&request->cwa_checksums.cwa_checksums_val[i];
		chunk_owner4 owner = {
			.co_cohort_id = request->cwa_cohort_id,
			.co_client_id = request->cwa_client_id,
			.co_id = request->cwa_co_ids.cwa_co_ids_val[i],
		};
		size_t offset = (size_t)i * request->cwa_chunk_size;
		uint32_t length = request->cwa_chunks.cwa_chunks_len - offset;

		if (length > request->cwa_chunk_size)
			length = request->cwa_chunk_size;
		ret = chunk_checksum_request_verify(
			checksum, &request->cwa_guard, &owner,
			request->cwa_payload_id,
			(const uint8_t *)request->cwa_chunks.cwa_chunks_val +
				offset,
			length);
		if (ret == -EBADMSG && entries[i].status != NFS4ERR_IO)
			return -EINVAL;
		if (ret && ret != -EBADMSG)
			return ret;
	}
	return 0;
}

int reffs_v4_retained_write_select_result_at(
	const struct reffs_v4_retained_write_stage_inputs *inputs,
	const CHUNK_WRITE4args *request,
	const struct reffs_v4_write_result_entry *entries, size_t entry_count,
	stable_how4 committed, const uint8_t verifier[NFS4_VERIFIER_SIZE],
	uint64_t response_budget, const char *current_temp_name,
	bool *manifest_linked, bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN],
	CHUNK_WRITE4res *result)
{
	CHUNK_WRITE4res staged;
	struct reffs_v4_retained_manifest *selected = NULL;
	struct reffs_v4_retained_manifest *prior = NULL;
	struct reffs_v4_inode_record selected_inode;
	struct reffs_v4_write_request_check checked;
	uint32_t count, accepted = 0;
	int ret;

	if (manifest_linked)
		*manifest_linked = false;
	if (selection_visible)
		*selection_visible = false;
	if (!inputs || !request || !manifest_linked || !selection_visible ||
	    !selected_current || !result || !verifier || !current_temp_name ||
	    (inputs->changed_count &&
	     (!inputs->changed_indices || !inputs->owners)) ||
	    inputs->changed_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    !request->cwa_chunk_size ||
	    request->cwa_chunk_size > CHUNK_MAX_PAYLOAD_BYTES ||
	    request->cwa_chunks.cwa_chunks_len > CHUNK_MAX_PAYLOAD_BYTES ||
	    (request->cwa_chunks.cwa_chunks_len &&
	     !request->cwa_chunks.cwa_chunks_val))
		return -EINVAL;
	count = request->cwa_chunks.cwa_chunks_len / request->cwa_chunk_size +
		(request->cwa_chunks.cwa_chunks_len % request->cwa_chunk_size !=
		 0);
	if (count > CHUNK_MAX_CHUNKS_PER_OP || count != entry_count ||
	    (count &&
	     (!entries || !request->cwa_co_ids.cwa_co_ids_val ||
	      request->cwa_offset > UINT64_MAX - (uint64_t)(count - 1))) ||
	    request->cwa_co_ids.cwa_co_ids_len != count)
		return -EINVAL;
	for (uint32_t i = 0; i < count; i++) {
		uint64_t index = request->cwa_offset + i;
		bool changed = false;

		if (entries[i].owner.co_cohort_id != request->cwa_cohort_id ||
		    entries[i].owner.co_client_id != request->cwa_client_id ||
		    entries[i].owner.co_id !=
			    request->cwa_co_ids.cwa_co_ids_val[i] ||
		    entries[i].activated)
			return -EINVAL;
		for (uint32_t j = 0; j < inputs->changed_count; j++)
			if (inputs->changed_indices[j] == index)
				changed = true;
		if (changed != (entries[i].status == NFS4_OK))
			return -EINVAL;
		if (changed)
			accepted++;
	}
	if (accepted != inputs->changed_count)
		return -EINVAL;
	ret = reffs_v4_retained_manifest_decode(inputs->old_manifest,
						inputs->old_manifest_length,
						inputs->max_rows, &prior);
	if (ret)
		return ret;
	ret = write_result_checksum_statuses_check(request, entries, count,
						   prior->checksum_algorithm);
	reffs_v4_retained_manifest_free(prior);
	if (ret)
		return ret;
	ret = reffs_v4_checksum_plan_write_wire(entries, count,
						request->cwa_stable, committed,
						verifier, response_budget,
						&staged);
	if (ret)
		return ret;
	if (!inputs->changed_count) {
		if (inputs->writer_client_id != request->cwa_client_id ||
		    !inputs->inode_name || !inputs->store_id ||
		    !inputs->super_id || !inputs->inode_no ||
		    !inputs->old_current || !inputs->old_manifest ||
		    inputs->max_rows > REFFS_V4_RETAINED_MAX_ROWS) {
			ret = -EINVAL;
			goto out_staged;
		}
		ret = reffs_v4_retained_root_select_at(
			inputs->dirfd, inputs->inode_name, inputs->store_id,
			inputs->super_id, inputs->inode_no, inputs->max_rows,
			&selected_inode, &selected);
		if (ret)
			goto out_staged;
		ret = reffs_v4_retained_basis_check_at(
			inputs->dirfd, inputs->old_current,
			inputs->old_current_length, inputs->old_manifest,
			inputs->old_manifest_length);
		if (!ret)
			ret = reffs_v4_retained_candidate_references_check_at(
				inputs->dirfd, &selected_inode,
				inputs->old_current, inputs->old_current_length,
				inputs->old_manifest,
				inputs->old_manifest_length, inputs->max_rows);
		if (!ret && selected->nominal_stride != request->cwa_chunk_size)
			ret = -EINVAL;
		if (!ret)
			ret = reffs_v4_checksum_write_request_check(
				request, selected->checksum_algorithm,
				&checked);
		reffs_v4_retained_manifest_free(selected);
		if (ret)
			goto out_staged;
		memcpy(selected_current, inputs->old_current,
		       REFFS_V4_RETAINED_CURRENT_LEN);
		*result = staged;
		return 0;
	}
	ret = reffs_v4_retained_write_select_request_checked_at(
		inputs, request, current_temp_name, manifest_linked,
		selection_visible, selected_current);
	if (ret)
		goto out_staged;
	*result = staged;
	return 0;
out_staged:
	reffs_v4_checksum_plan_write_wire_free(&staged);
	return ret;
}

int reffs_v4_retained_lifecycle_candidate_check_at(
	const struct reffs_v4_retained_lifecycle_check_inputs *inputs,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *prior = NULL, *next = NULL;
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (!inputs || inputs->dirfd < 0 || !inputs->inode ||
	    !inputs->old_current || !inputs->old_manifest ||
	    !inputs->next_manifest || !inputs->changed_indices ||
	    !inputs->owners || !inputs->changed_count || !planned_current ||
	    inputs->changed_count > CHUNK_MAX_CHUNKS_PER_OP ||
	    inputs->max_rows > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	for (uint32_t i = 0; i < inputs->changed_count; i++) {
		const chunk_owner4 *owner = &inputs->owners[i];

		if (!owner->co_client_id)
			return -EINVAL;
		for (uint32_t j = 0; j < i; j++) {
			const chunk_owner4 *earlier = &inputs->owners[j];

			if (owner->co_cohort_id == earlier->co_cohort_id &&
			    owner->co_client_id == earlier->co_client_id &&
			    owner->co_id == earlier->co_id)
				return -EINVAL;
		}
	}
	ret = reffs_v4_retained_lifecycle_current_plan(
		inputs->inode, inputs->old_current, inputs->old_current_length,
		inputs->old_manifest, inputs->old_manifest_length,
		inputs->next_manifest, inputs->next_manifest_length,
		inputs->max_rows, inputs->step, inputs->changed_indices,
		inputs->changed_count, staged);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(inputs->old_manifest,
						inputs->old_manifest_length,
						inputs->max_rows, &prior);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(inputs->next_manifest,
						inputs->next_manifest_length,
						inputs->max_rows, &next);
	if (ret)
		goto out;
	ret = reffs_v4_retained_candidate_references_check_at(
		inputs->dirfd, inputs->inode, staged, sizeof(staged),
		inputs->next_manifest, inputs->next_manifest_length,
		inputs->max_rows);
	if (ret)
		goto out;
	for (uint32_t i = 0; i < inputs->changed_count; i++) {
		const struct reffs_v4_retained_row *old =
			find_row(prior, inputs->changed_indices[i]);
		struct reffs_v4_retained_generation generation;
		const chunk_owner4 *owner = &inputs->owners[i];
		uint8_t *bytes = NULL;
		size_t length = 0;

		if (!old) {
			ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_retained_generation_read_join_at(
			inputs->dirfd, next, old->index,
			inputs->step == REFFS_V4_RETAINED_FINALIZE ?
				REFFS_V4_RETAINED_SUCCESSOR :
				REFFS_V4_RETAINED_VISIBLE,
			&bytes, &length, &generation);
		if (ret)
			goto out;
		ret = generation.owner_cohort != owner->co_cohort_id ||
				      generation.owner_client !=
					      owner->co_client_id ||
				      generation.owner_id != owner->co_id ||
				      memcmp(generation.predecessor_id,
					     old->visible_id, 16) ?
			      -EBADMSG :
			      0;
		free(bytes);
		if (ret)
			goto out;
	}
	memcpy(planned_current, staged, sizeof(staged));
out:
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(prior);
	return ret;
}

int reffs_v4_retained_lifecycle_select_checked_at(
	const struct reffs_v4_retained_lifecycle_check_inputs *inputs,
	const char *inode_name, const char *manifest_temp_name,
	const char *current_temp_name, bool *manifest_linked,
	bool *selection_visible,
	uint8_t selected_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_retained_manifest *prior = NULL, *next = NULL;
	struct reffs_v4_retained_manifest *selected = NULL;
	struct reffs_v4_inode_record selected_inode;
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t staged_again[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (manifest_linked)
		*manifest_linked = false;
	if (selection_visible)
		*selection_visible = false;
	if (!inputs || !inputs->inode || !inode_name || !manifest_temp_name ||
	    !current_temp_name || !manifest_linked || !selection_visible ||
	    manifest_linked == selection_visible || !selected_current)
		return -EINVAL;
	ret = reffs_v4_retained_lifecycle_candidate_check_at(inputs, staged);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(inputs->old_manifest,
						inputs->old_manifest_length,
						inputs->max_rows, &prior);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(inputs->next_manifest,
						inputs->next_manifest_length,
						inputs->max_rows, &next);
	if (ret)
		goto out;
	ret = reffs_v4_retained_root_select_at(
		inputs->dirfd, inode_name, inputs->inode->store_id,
		inputs->inode->super_id, inputs->inode->inode_no,
		inputs->max_rows, &selected_inode, &selected);
	if (ret)
		goto out;
	if (selected_inode.revision != inputs->inode->revision ||
	    memcmp(selected_inode.file_id, inputs->inode->file_id, 16) ||
	    selected_inode.phase != REFFS_V4_INODE_ENABLED) {
		ret = -EBADMSG;
		goto out;
	}
	if (!memcmp(selected->manifest_id, next->manifest_id, 16) &&
	    selected->sequence == next->sequence)
		goto select;
	if (memcmp(selected->manifest_id, prior->manifest_id, 16) ||
	    selected->sequence != prior->sequence) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_retained_lifecycle_manifest_stage_at(
		inputs->dirfd, inode_name, manifest_temp_name,
		inputs->inode->store_id, inputs->inode->super_id,
		inputs->inode->inode_no, inputs->old_current,
		inputs->old_current_length, inputs->old_manifest,
		inputs->old_manifest_length, inputs->next_manifest,
		inputs->next_manifest_length, inputs->max_rows, inputs->step,
		inputs->changed_indices, inputs->changed_count, manifest_linked,
		staged_again);
	if (ret)
		goto out;
	if (memcmp(staged, staged_again, sizeof(staged))) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_retained_lifecycle_candidate_check_at(inputs,
							     staged_again);
	if (ret)
		goto out;
select:
	ret = reffs_v4_retained_write_current_replace_at(
		inputs->dirfd, current_temp_name, inputs->old_current, staged,
		inputs->next_manifest, inputs->next_manifest_length,
		selection_visible);
	if (!ret)
		ret = reffs_v4_retained_lifecycle_candidate_check_at(
			inputs, staged_again);
out:
	if (!ret)
		memcpy(selected_current, staged, sizeof(staged));
	reffs_v4_retained_manifest_free(selected);
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(prior);
	return ret;
}

static int retained_complete_inspect(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	uint32_t max_rows, struct reffs_v4_native_binding *binding_result,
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
	int inode_dirfd, const char *inode_name, const uint8_t *handle_bytes,
	size_t handle_len, uint64_t superblock_no, uint32_t max_rows,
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
	ret = retained_complete_inspect(backend_path, root_dirfd, state_dirfd,
					inode_dirfd, inode_name,
					handle.inode_no, max_rows, &binding,
					&inode, &manifest);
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
	return retained_complete_resolve_handle(
		backend_path, -1, state_dirfd, inode_dirfd, inode_name,
		handle_bytes, handle_len, superblock_no, max_rows,
		binding_result, inode_result, manifest_result);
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
	return retained_complete_resolve_handle(
		backend_path, root_dirfd, state_dirfd, inode_dirfd, inode_name,
		handle_bytes, handle_len, superblock_no, max_rows,
		binding_result, inode_result, manifest_result);
}
