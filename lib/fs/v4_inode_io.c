/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/v4_inode_io.h"
#include "reffs/filehandle_v2.h"
#include "reffs/v4_retained_root_file.h"

static bool basename_valid(const char *name)
{
	if (!name || !*name || !strcmp(name, ".") || !strcmp(name, ".."))
		return false;
	size_t len = strnlen(name, NAME_MAX + 1);
	return len <= NAME_MAX && !strchr(name, '/');
}

/* Seams for offline publication-cut controls; normal calls sync the fd. */
__attribute__((weak)) int reffs_v4_inode_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_inode_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

int reffs_v4_inode_read_at(int dirfd, const char *name,
			   const uint8_t store_id[16],
			   const uint8_t super_id[16], uint64_t inode_no,
			   struct reffs_v4_inode_record *record)
{
	if (dirfd < 0 || !basename_valid(name) || !store_id || !super_id ||
	    !inode_no || !record)
		return -EINVAL;
	int fd = openat(dirfd, name,
			O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	struct stat before;
	int ret = 0;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size < REFFS_V4_INODE_MIN_LEN ||
	    before.st_size > REFFS_V4_INODE_MAX_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	size_t length = (size_t)before.st_size;
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t done = 0;
	while (done < length) {
		ssize_t n = read(fd, bytes + done, length - done);
		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	uint8_t extra;
	ssize_t n;
	do {
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n != 0) {
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	struct stat after;
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size) {
		ret = -EBADMSG;
		goto out;
	}
	struct reffs_v4_inode_record decoded;
	ret = reffs_v4_inode_decode(bytes, length, &decoded);
	if (ret)
		goto out;
	if (memcmp(decoded.store_id, store_id, 16) ||
	    memcmp(decoded.super_id, super_id, 16) ||
	    decoded.inode_no != inode_no) {
		ret = -EBADMSG;
		goto out;
	}
	if (close(fd) < 0)
		return -errno;
	*record = decoded;
	return 0;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;
}

int reffs_v4_inode_resolve_handle_at(int dirfd, const uint8_t *handle_bytes,
				     size_t handle_len,
				     const uint8_t store_id[16],
				     const uint8_t super_id[16],
				     uint64_t superblock_no,
				     struct reffs_v4_inode_record *record)
{
	if (dirfd < 0 || !handle_bytes || !store_id || !super_id ||
	    !superblock_no || !record)
		return -EINVAL;
	struct reffs_filehandle_v2 handle;
	int ret = reffs_filehandle_v2_decode(handle_bytes, handle_len, &handle);
	if (ret)
		return ret;
	if (memcmp(handle.store_id, store_id, 16) ||
	    memcmp(handle.filesystem_id, super_id, 16) ||
	    handle.superblock_no != superblock_no)
		return -EBADMSG;
	char name[64];
	int n = snprintf(name, sizeof(name), "ino_%" PRIu64 ".meta",
			 handle.inode_no);
	if (n < 0 || (size_t)n >= sizeof(name))
		return -EINVAL;
	struct reffs_v4_inode_record loaded;
	ret = reffs_v4_inode_read_at(dirfd, name, store_id, super_id,
				     handle.inode_no, &loaded);
	if (ret)
		return ret;
	if (memcmp(loaded.file_id, handle.birth_id, 16))
		return -EBADMSG;
	*record = loaded;
	return 0;
}

int reffs_v4_inode_publish_preparing_at(
	int dirfd, const char *temp_name, const char *final_name,
	const struct reffs_v4_inode_record *record, bool *linked)
{
	if (dirfd < 0 || !basename_valid(temp_name) ||
	    !basename_valid(final_name) || !strcmp(temp_name, final_name) ||
	    !record || !linked)
		return -EINVAL;
	*linked = false;
	if (record->phase != REFFS_V4_INODE_PREPARING)
		return -EINVAL;
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t length = 0;
	int ret = reffs_v4_inode_encode(record, bytes, sizeof(bytes), &length);
	if (ret)
		return ret;
	struct stat existing;
	if (fstatat(dirfd, final_name, &existing, AT_SYMLINK_NOFOLLOW) == 0)
		return -EEXIST;
	if (errno != ENOENT)
		return -errno;
	int fd = openat(dirfd, temp_name,
			O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
			0600);
	if (fd < 0)
		return -errno;
	size_t done = 0;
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
	if (!ret && reffs_v4_inode_sync_file(fd) < 0)
		ret = -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret; /* retain the temp file for explicit disposition */
	if (linkat(dirfd, temp_name, dirfd, final_name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	if (reffs_v4_inode_sync_directory(dirfd) < 0)
		return -errno;
	return 0;
}

int reffs_v4_inode_resume_preparing_at(
	int dirfd, const char *temp_name, const char *final_name,
	const struct reffs_v4_inode_record *record, bool *linked)
{
	struct reffs_v4_inode_record cold;
	struct stat source, existing;
	uint8_t expected_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t cold_bytes[REFFS_V4_INODE_MAX_LEN];
	size_t expected_len = 0, cold_len = 0;
	int fd, ret;

	if (dirfd < 0 || !basename_valid(temp_name) ||
	    !basename_valid(final_name) || !strcmp(temp_name, final_name) ||
	    !record || !linked)
		return -EINVAL;
	*linked = false;
	if (record->phase != REFFS_V4_INODE_PREPARING)
		return -EINVAL;
	ret = reffs_v4_inode_encode(record, expected_bytes,
				    sizeof(expected_bytes), &expected_len);
	if (ret)
		return ret;
	if (fstatat(dirfd, final_name, &existing, AT_SYMLINK_NOFOLLOW) == 0)
		return -EEXIST;
	if (errno != ENOENT)
		return -errno;
	ret = reffs_v4_inode_read_at(dirfd, temp_name, record->store_id,
				     record->super_id, record->inode_no, &cold);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(&cold, cold_bytes, sizeof(cold_bytes),
				    &cold_len);
	if (ret)
		return ret;
	if (expected_len != cold_len ||
	    memcmp(expected_bytes, cold_bytes, expected_len))
		return -ESTALE;
	fd = openat(dirfd, temp_name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &source) < 0)
		ret = -errno;
	else if (!S_ISREG(source.st_mode) ||
		 source.st_size != (off_t)expected_len)
		ret = -EBADMSG;
	else if (reffs_v4_inode_sync_file(fd) < 0)
		ret = -errno;
	else
		ret = 0;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (linkat(dirfd, temp_name, dirfd, final_name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	if (reffs_v4_inode_sync_directory(dirfd) < 0)
		return -errno;
	return 0;
}

int reffs_v4_inode_enable_empty_at(int dirfd, const char *temp_name,
				   const char *inode_name,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   uint64_t inode_no, uint32_t max_rows,
				   bool *renamed)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record previous, fresh, enabled;
	uint8_t previous_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t fresh_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t enabled_bytes[REFFS_V4_INODE_MAX_LEN];
	size_t previous_len = 0, fresh_len = 0, enabled_len = 0;
	size_t done = 0;
	int fd, ret;

	if (dirfd < 0 || !basename_valid(temp_name) ||
	    !basename_valid(inode_name) || !strcmp(temp_name, inode_name) ||
	    !strcmp(temp_name, "CURRENT") ||
	    !strncmp(temp_name, "manifest-", 9) ||
	    !strcmp(inode_name, "CURRENT") || !store_id || !super_id ||
	    !inode_no || !renamed)
		return -EINVAL;
	*renamed = false;
	ret = reffs_v4_retained_root_select_at(dirfd, inode_name, store_id,
					       super_id, inode_no, max_rows,
					       &previous, &manifest);
	if (ret)
		return ret;
	if (previous.phase == REFFS_V4_INODE_ENABLED) {
		ret = -EALREADY;
		goto out_manifest;
	}
	if (previous.phase != REFFS_V4_INODE_PREPARING || manifest->count ||
	    manifest->high_water || previous.revision == UINT64_MAX) {
		ret = -EINVAL;
		goto out_manifest;
	}
	reffs_v4_retained_manifest_free(manifest);
	manifest = NULL;
	ret = reffs_v4_inode_encode(&previous, previous_bytes,
				    sizeof(previous_bytes), &previous_len);
	if (ret)
		return ret;
	enabled = previous;
	enabled.phase = REFFS_V4_INODE_ENABLED;
	enabled.revision++;
	ret = reffs_v4_inode_encode(&enabled, enabled_bytes,
				    sizeof(enabled_bytes), &enabled_len);
	if (ret)
		return ret;
	fd = openat(dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (done < enabled_len) {
		ssize_t n = write(fd, enabled_bytes + done, enabled_len - done);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		break;
	}
	if (!ret && reffs_v4_inode_sync_file(fd) < 0)
		ret = -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret; /* temp remains for explicit disposition */
	ret = reffs_v4_inode_read_at(dirfd, inode_name, store_id, super_id,
				     inode_no, &fresh);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(&fresh, fresh_bytes, sizeof(fresh_bytes),
				    &fresh_len);
	if (ret)
		return ret;
	if (fresh_len != previous_len ||
	    memcmp(fresh_bytes, previous_bytes, previous_len))
		return -ESTALE;
	if (renameat(dirfd, temp_name, dirfd, inode_name) < 0)
		return -errno;
	*renamed = true;
	if (reffs_v4_inode_sync_directory(dirfd) < 0)
		return -errno;
	return 0;
out_manifest:
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}
