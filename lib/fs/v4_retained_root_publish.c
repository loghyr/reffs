/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/sha.h>

#include "reffs/v4_inode_io.h"
#include "reffs/v4_retained_root_file.h"

#define INITIAL_MANIFEST_LEN \
	(REFFS_V4_RETAINED_MANIFEST_HEADER + REFFS_V4_RETAINED_MANIFEST_SEAL)

__attribute__((weak)) int reffs_v4_retained_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_retained_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, NAME_MAX + 1) <= NAME_MAX && !strchr(name, '/');
}

static int verify_exact_mode_at(int dirfd, const char *name,
				const uint8_t *expected, size_t length,
				bool sync_file)
{
	struct stat before, after;
	uint8_t bytes[4096], extra;
	size_t done = 0;
	ssize_t n;
	int fd, ret = 0;

	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) || before.st_size != (off_t)length) {
		ret = -EBADMSG;
		goto out;
	}
	while (done < length) {
		size_t count = length - done;

		if (count > sizeof(bytes))
			count = sizeof(bytes);
		n = read(fd, bytes, count);
		if (n > 0) {
			if (memcmp(bytes, expected + done, (size_t)n)) {
				ret = -EBADMSG;
				goto out;
			}
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	do {
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n != 0) {
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size ||
	    before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
	    before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
	    before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
	    before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
		ret = -EBADMSG;
	if (!ret && sync_file && reffs_v4_retained_sync_file(fd) < 0)
		ret = -errno;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;
}

static int verify_exact_at(int dirfd, const char *name, const uint8_t *expected,
			   size_t length)
{
	return verify_exact_mode_at(dirfd, name, expected, length, true);
}

int reffs_v4_retained_basis_check_at(int dirfd, const uint8_t *old_current,
				     size_t old_current_length,
				     const uint8_t *old_manifest,
				     size_t old_manifest_length)
{
	struct reffs_v4_retained_current current;
	char name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	int ret;

	if (dirfd < 0 || !old_current || !old_manifest ||
	    old_current_length != REFFS_V4_RETAINED_CURRENT_LEN ||
	    !old_manifest_length)
		return -EINVAL;
	ret = reffs_v4_retained_current_decode(old_current, old_current_length,
					       &current);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_name(current.manifest_id, name);
	if (ret)
		return ret;
	ret = verify_exact_at(dirfd, "CURRENT", old_current,
			      old_current_length);
	if (ret)
		return ret;
	return verify_exact_at(dirfd, name, old_manifest, old_manifest_length);
}

static int publish_one_at(int dirfd, const char *temp_name,
			  const char *final_name, const uint8_t *bytes,
			  size_t length, bool *linked)
{
	struct stat existing;
	size_t done = 0;
	int fd, ret = 0;

	if (fstatat(dirfd, final_name, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
		ret = verify_exact_at(dirfd, final_name, bytes, length);
		if (ret)
			return ret;
		return reffs_v4_retained_sync_directory(dirfd) < 0 ? -errno : 0;
	}
	if (errno != ENOENT)
		return -errno;
	fd = openat(dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		break;
	}
	if (!ret && reffs_v4_retained_sync_file(fd) < 0)
		ret = -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret; /* Retain temporary file for explicit disposition. */
	if (linkat(dirfd, temp_name, dirfd, final_name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	if (reffs_v4_retained_sync_directory(dirfd) < 0)
		return -errno;
	return verify_exact_at(dirfd, final_name, bytes, length);
}

int reffs_v4_retained_root_publish_initial_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const char *current_temp_name, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no,
	const uint8_t *manifest_bytes, size_t manifest_length,
	bool *manifest_linked, bool *current_linked)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_retained_current current = { 0 };
	struct reffs_v4_inode_record inode;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t current_bytes[REFFS_V4_RETAINED_CURRENT_LEN];
	int ret;

	if (dirfd < 0 || !basename_valid(inode_name) ||
	    !basename_valid(manifest_temp_name) ||
	    !basename_valid(current_temp_name) ||
	    !strcmp(inode_name, "CURRENT") ||
	    !strcmp(inode_name, manifest_temp_name) ||
	    !strcmp(inode_name, current_temp_name) ||
	    !strcmp(manifest_temp_name, current_temp_name) ||
	    !strcmp(manifest_temp_name, "CURRENT") ||
	    !strcmp(current_temp_name, "CURRENT") || !store_id || !super_id ||
	    !inode_no || !manifest_bytes || !manifest_linked ||
	    !current_linked || manifest_linked == current_linked ||
	    manifest_length != INITIAL_MANIFEST_LEN)
		return -EINVAL;
	*manifest_linked = false;
	*current_linked = false;
	ret = reffs_v4_inode_read_at(dirfd, inode_name, store_id, super_id,
				     inode_no, &inode);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_PREPARING)
		return -EALREADY;
	ret = reffs_v4_retained_manifest_decode(manifest_bytes, manifest_length,
						0, &manifest);
	if (ret)
		return ret;
	if (manifest->count || manifest->high_water ||
	    memcmp(manifest->store_id, inode.store_id, 16) ||
	    memcmp(manifest->super_id, inode.super_id, 16) ||
	    memcmp(manifest->file_id, inode.file_id, 16) ||
	    manifest->inode_no != inode.inode_no) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_retained_manifest_name(manifest->manifest_id,
					      manifest_name);
	if (ret)
		goto out;
	if (!strcmp(inode_name, manifest_name) ||
	    !strcmp(manifest_temp_name, manifest_name) ||
	    !strcmp(current_temp_name, manifest_name)) {
		ret = -EINVAL;
		goto out;
	}
	memcpy(current.store_id, manifest->store_id, 16);
	memcpy(current.file_id, manifest->file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	if (!SHA256(manifest_bytes, manifest_length, current.manifest_digest)) {
		ret = -EIO;
		goto out;
	}
	ret = reffs_v4_retained_current_encode(&current, current_bytes);
	if (ret)
		goto out;
	ret = publish_one_at(dirfd, manifest_temp_name, manifest_name,
			     manifest_bytes, manifest_length, manifest_linked);
	if (ret)
		goto out;
	ret = publish_one_at(dirfd, current_temp_name, "CURRENT", current_bytes,
			     sizeof(current_bytes), current_linked);
out:
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}

static int retained_manifest_stage_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const uint8_t store_id[16], const uint8_t super_id[16],
	uint64_t inode_no, const uint8_t *old_current_bytes,
	size_t old_current_length, const uint8_t *old_manifest_bytes,
	size_t old_manifest_length, const uint8_t *successor_manifest_bytes,
	size_t successor_manifest_length, uint32_t max_rows,
	const uint64_t *changed_indices, uint32_t changed_count, bool write,
	enum reffs_v4_retained_lifecycle_step step, bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	struct reffs_v4_inode_record inode;
	struct reffs_v4_retained_current old_current, next_current;
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN];
	char old_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char next_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	int ret;

	if (manifest_linked)
		*manifest_linked = false;
	if (dirfd < 0 || !basename_valid(inode_name) ||
	    !basename_valid(manifest_temp_name) ||
	    !strcmp(inode_name, "CURRENT") ||
	    !strcmp(manifest_temp_name, "CURRENT") ||
	    !strcmp(inode_name, manifest_temp_name) || !store_id || !super_id ||
	    !inode_no || !old_current_bytes || !old_manifest_bytes ||
	    !successor_manifest_bytes || !changed_indices || !changed_count ||
	    !manifest_linked || !planned_current ||
	    old_current_length != REFFS_V4_RETAINED_CURRENT_LEN ||
	    max_rows > REFFS_V4_RETAINED_MAX_ROWS)
		return -EINVAL;
	ret = reffs_v4_inode_read_at(dirfd, inode_name, store_id, super_id,
				     inode_no, &inode);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_ENABLED)
		return -EALREADY;
	ret = write ? reffs_v4_retained_write_current_plan(
			      &inode, old_current_bytes, old_current_length,
			      old_manifest_bytes, old_manifest_length,
			      successor_manifest_bytes,
			      successor_manifest_length, max_rows,
			      changed_indices, changed_count, staged) :
		      reffs_v4_retained_lifecycle_current_plan(
			      &inode, old_current_bytes, old_current_length,
			      old_manifest_bytes, old_manifest_length,
			      successor_manifest_bytes,
			      successor_manifest_length, max_rows, step,
			      changed_indices, changed_count, staged);
	if (ret)
		return ret;
	ret = reffs_v4_retained_current_decode(
		old_current_bytes, old_current_length, &old_current);
	if (ret)
		return ret;
	ret = reffs_v4_retained_current_decode(staged, sizeof(staged),
					       &next_current);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_name(old_current.manifest_id,
					      old_name);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_name(next_current.manifest_id,
					      next_name);
	if (ret)
		return ret;
	if (!strcmp(inode_name, old_name) || !strcmp(inode_name, next_name) ||
	    !strcmp(manifest_temp_name, old_name) ||
	    !strcmp(manifest_temp_name, next_name))
		return -EINVAL;
	ret = verify_exact_at(dirfd, "CURRENT", old_current_bytes,
			      old_current_length);
	if (ret)
		return ret == -ENOENT ? -EBADMSG : ret;
	ret = verify_exact_at(dirfd, old_name, old_manifest_bytes,
			      old_manifest_length);
	if (ret)
		return ret == -ENOENT ? -EBADMSG : ret;
	ret = publish_one_at(dirfd, manifest_temp_name, next_name,
			     successor_manifest_bytes,
			     successor_manifest_length, manifest_linked);
	if (!ret)
		memcpy(planned_current, staged, sizeof(staged));
	return ret;
}

int reffs_v4_retained_write_manifest_stage_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const uint8_t store_id[16], const uint8_t super_id[16],
	uint64_t inode_no, const uint8_t *old_current_bytes,
	size_t old_current_length, const uint8_t *old_manifest_bytes,
	size_t old_manifest_length, const uint8_t *successor_manifest_bytes,
	size_t successor_manifest_length, uint32_t max_rows,
	const uint64_t *changed_indices, uint32_t changed_count,
	bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	return retained_manifest_stage_at(
		dirfd, inode_name, manifest_temp_name, store_id, super_id,
		inode_no, old_current_bytes, old_current_length,
		old_manifest_bytes, old_manifest_length,
		successor_manifest_bytes, successor_manifest_length, max_rows,
		changed_indices, changed_count, true,
		REFFS_V4_RETAINED_FINALIZE, manifest_linked, planned_current);
}

int reffs_v4_retained_lifecycle_manifest_stage_at(
	int dirfd, const char *inode_name, const char *manifest_temp_name,
	const uint8_t store_id[16], const uint8_t super_id[16],
	uint64_t inode_no, const uint8_t *old_current_bytes,
	size_t old_current_length, const uint8_t *old_manifest_bytes,
	size_t old_manifest_length, const uint8_t *next_manifest_bytes,
	size_t next_manifest_length, uint32_t max_rows,
	enum reffs_v4_retained_lifecycle_step step,
	const uint64_t *changed_indices, uint32_t changed_count,
	bool *manifest_linked,
	uint8_t planned_current[REFFS_V4_RETAINED_CURRENT_LEN])
{
	return retained_manifest_stage_at(
		dirfd, inode_name, manifest_temp_name, store_id, super_id,
		inode_no, old_current_bytes, old_current_length,
		old_manifest_bytes, old_manifest_length, next_manifest_bytes,
		next_manifest_length, max_rows, changed_indices, changed_count,
		false, step, manifest_linked, planned_current);
}

int reffs_v4_retained_write_current_replace_at(
	int dirfd, const char *temp_name, const uint8_t *old_current_bytes,
	const uint8_t *next_current_bytes, const uint8_t *next_manifest_bytes,
	size_t next_manifest_length, bool *selection_visible)
{
	struct reffs_v4_retained_current old_current, next_current;
	struct reffs_v4_retained_manifest *next_manifest = NULL;
	char next_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	size_t done = 0;
	int fd, ret;

	if (selection_visible)
		*selection_visible = false;
	if (dirfd < 0 || !basename_valid(temp_name) ||
	    !strcmp(temp_name, "CURRENT") || !old_current_bytes ||
	    !next_current_bytes || !next_manifest_bytes || !selection_visible)
		return -EINVAL;
	ret = reffs_v4_retained_current_decode(
		old_current_bytes, REFFS_V4_RETAINED_CURRENT_LEN, &old_current);
	if (ret)
		return ret;
	ret = reffs_v4_retained_current_decode(next_current_bytes,
					       REFFS_V4_RETAINED_CURRENT_LEN,
					       &next_current);
	if (ret)
		return ret;
	ret = reffs_v4_retained_manifest_decode(next_manifest_bytes,
						next_manifest_length,
						REFFS_V4_RETAINED_MAX_ROWS,
						&next_manifest);
	if (ret)
		return ret;
	if (old_current.sequence == UINT64_MAX ||
	    next_current.sequence != old_current.sequence + 1 ||
	    memcmp(old_current.store_id, next_current.store_id, 16) ||
	    memcmp(old_current.file_id, next_current.file_id, 16) ||
	    memcmp(next_current.store_id, next_manifest->store_id, 16) ||
	    memcmp(next_current.file_id, next_manifest->file_id, 16) ||
	    memcmp(next_current.manifest_id, next_manifest->manifest_id, 16) ||
	    next_current.sequence != next_manifest->sequence ||
	    !SHA256(next_manifest_bytes, next_manifest_length, digest) ||
	    memcmp(next_current.manifest_digest, digest, sizeof(digest))) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_retained_manifest_name(next_current.manifest_id,
					      next_name);
	if (ret)
		goto out;
	if (!strcmp(temp_name, next_name)) {
		ret = -EINVAL;
		goto out;
	}
	ret = verify_exact_at(dirfd, next_name, next_manifest_bytes,
			      next_manifest_length);
	if (ret)
		goto out;
	ret = verify_exact_mode_at(dirfd, "CURRENT", next_current_bytes,
				   REFFS_V4_RETAINED_CURRENT_LEN, false);
	if (!ret) {
		*selection_visible = true;
		ret = verify_exact_at(dirfd, "CURRENT", next_current_bytes,
				      REFFS_V4_RETAINED_CURRENT_LEN);
		if (!ret && reffs_v4_retained_sync_directory(dirfd) < 0)
			ret = -errno;
		if (!ret)
			ret = verify_exact_at(dirfd, "CURRENT",
					      next_current_bytes,
					      REFFS_V4_RETAINED_CURRENT_LEN);
		goto out;
	}
	if (ret != -EBADMSG)
		goto out;
	ret = verify_exact_mode_at(dirfd, "CURRENT", old_current_bytes,
				   REFFS_V4_RETAINED_CURRENT_LEN, false);
	if (ret)
		goto out;
	fd = openat(dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}
	while (done < REFFS_V4_RETAINED_CURRENT_LEN) {
		ssize_t n = write(fd, next_current_bytes + done,
				  REFFS_V4_RETAINED_CURRENT_LEN - done);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		break;
	}
	if (!ret && reffs_v4_retained_sync_file(fd) < 0)
		ret = -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		goto out; /* Retain temp on an uncertain write/sync/close. */
	ret = verify_exact_at(dirfd, temp_name, next_current_bytes,
			      REFFS_V4_RETAINED_CURRENT_LEN);
	if (ret)
		goto out;
	ret = verify_exact_mode_at(dirfd, "CURRENT", old_current_bytes,
				   REFFS_V4_RETAINED_CURRENT_LEN, false);
	if (ret)
		goto out;
	ret = verify_exact_at(dirfd, next_name, next_manifest_bytes,
			      next_manifest_length);
	if (ret)
		goto out;
	/* A rename error can leave selection uncertain on some filesystems. */
	*selection_visible = true;
	if (renameat(dirfd, temp_name, dirfd, "CURRENT") < 0) {
		ret = -errno;
		goto out;
	}
	if (reffs_v4_retained_sync_directory(dirfd) < 0) {
		ret = -errno;
		goto out;
	}
	ret = verify_exact_at(dirfd, "CURRENT", next_current_bytes,
			      REFFS_V4_RETAINED_CURRENT_LEN);
out:
	reffs_v4_retained_manifest_free(next_manifest);
	return ret;
}
