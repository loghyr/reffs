/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nfs4/v4_issued_layout_io.h"

static const char hex[] = "0123456789abcdef";

static bool basename_valid(const char *name)
{
	if (!name || !*name || !strcmp(name, ".") || !strcmp(name, ".."))
		return false;
	return strnlen(name, 256) < 256 && !strchr(name, '/');
}

static void name_from_fields(const uint8_t file_id[16], uint64_t serial,
			     char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN])
{
	memcpy(name, "grant-", 6);
	for (unsigned int i = 0; i < 16; i++) {
		name[6 + i * 2] = hex[file_id[i] >> 4];
		name[7 + i * 2] = hex[file_id[i] & 15];
	}
	name[38] = '-';
	for (unsigned int i = 0; i < 16; i++)
		name[39 + i] = hex[(serial >> ((15 - i) * 4)) & 15];
	memcpy(name + 55, ".rec", 4);
	name[59] = '\0';
}

int reffs_v4_issued_layout_name_for(const uint8_t file_id[16],
				    uint64_t grant_serial, char *name,
				    size_t capacity)
{
	uint8_t any = 0;

	if (!file_id || !grant_serial || !name)
		return -EINVAL;
	if (capacity < REFFS_V4_ISSUED_LAYOUT_NAME_LEN)
		return -ENOSPC;
	for (size_t i = 0; i < 16; i++)
		any |= file_id[i];
	if (!any)
		return -EINVAL;
	name_from_fields(file_id, grant_serial, name);
	return 0;
}

int reffs_v4_issued_layout_name(const struct reffs_v4_issued_layout *record,
				char *name, size_t capacity)
{
	uint8_t bytes[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	char computed[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	size_t written;
	int ret;

	if (!record || !name)
		return -EINVAL;
	if (capacity < sizeof(computed))
		return -ENOSPC;
	ret = reffs_v4_issued_layout_encode(record, bytes, sizeof(bytes),
					    &written);
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_name_for(record->file_id,
					      record->grant_serial, computed,
					      sizeof(computed));
	if (ret)
		return ret;
	memcpy(name, computed, sizeof(computed));
	return 0;
}

__attribute__((weak)) int reffs_v4_issued_layout_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_issued_layout_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static int read_regular_at(int dirfd, const char *name, uint8_t **result,
			   size_t *result_len)
{
	struct stat before, after;
	uint8_t *bytes = NULL, extra;
	size_t length, done = 0;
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
	if (!S_ISREG(before.st_mode) ||
	    before.st_size < (off_t)(REFFS_V4_ISSUED_LAYOUT_HEADER_LEN + 1) ||
	    before.st_size > (off_t)REFFS_V4_ISSUED_LAYOUT_MAX_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	length = (size_t)before.st_size;
	bytes = malloc(length);
	if (!bytes) {
		ret = -ENOMEM;
		goto out;
	}
	while (done < length) {
		n = read(fd, bytes + done, length - done);
		if (n > 0) {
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
	    before.st_size != after.st_size)
		ret = -EBADMSG;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret) {
		free(bytes);
		return ret;
	}
	*result = bytes;
	*result_len = length;
	return 0;
}

int reffs_v4_issued_layout_read_at(int dirfd, const char *name,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   uint64_t grant_serial,
				   struct reffs_v4_issued_layout *record,
				   uint8_t *body_out, size_t body_capacity)
{
	struct reffs_v4_issued_layout staged;
	char expected[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t *bytes = NULL, *body = NULL;
	size_t length;
	int ret;

	if (dirfd < 0 || !basename_valid(name) || !store_id || !super_id ||
	    !file_id || !inode_no || !grant_serial || !record || !body_out)
		return -EINVAL;
	ret = read_regular_at(dirfd, name, &bytes, &length);
	if (ret)
		return ret;
	body = malloc(REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	if (!body) {
		ret = -ENOMEM;
		goto out;
	}
	ret = reffs_v4_issued_layout_decode(bytes, length, &staged, body,
					    REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	if (ret)
		goto out;
	name_from_fields(staged.file_id, staged.grant_serial, expected);
	if (strcmp(name, expected) || memcmp(staged.store_id, store_id, 16) ||
	    memcmp(staged.super_id, super_id, 16) ||
	    memcmp(staged.file_id, file_id, 16) ||
	    staged.inode_no != inode_no ||
	    staged.grant_serial != grant_serial) {
		ret = -EBADMSG;
		goto out;
	}
	if (body_capacity < staged.body_len) {
		ret = -ENOSPC;
		goto out;
	}
	memcpy(body_out, body, staged.body_len);
	staged.body = body_out;
	*record = staged;
out:
	free(body);
	free(bytes);
	return ret;
}

static int sync_existing(int dirfd, const char *name, const uint8_t *expected,
			 size_t expected_len)
{
	uint8_t *bytes = NULL;
	size_t length;
	int fd, ret;

	ret = read_regular_at(dirfd, name, &bytes, &length);
	if (ret)
		return ret;
	ret = length == expected_len && !memcmp(bytes, expected, length) ?
		      0 :
		      -EBADMSG;
	free(bytes);
	if (ret)
		return ret;
	fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	ret = reffs_v4_issued_layout_sync_file(fd) < 0 ? -errno : 0;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_issued_layout_sync_directory(dirfd) < 0 ? -errno : 0;
}

int reffs_v4_issued_layout_publish_at(
	int dirfd, const char *temp_name,
	const struct reffs_v4_issued_layout *record, bool *linked)
{
	uint8_t bytes[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	char final_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	struct stat existing;
	size_t length, done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !record || !linked)
		return -EINVAL;
	ret = reffs_v4_issued_layout_encode(record, bytes, sizeof(bytes),
					    &length);
	if (ret)
		return ret;
	name_from_fields(record->file_id, record->grant_serial, final_name);
	if (!strcmp(temp_name, final_name))
		return -EINVAL;
	if (fstatat(dirfd, final_name, &existing, AT_SYMLINK_NOFOLLOW) == 0)
		return sync_existing(dirfd, final_name, bytes, length);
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
		goto out;
	}
	ret = reffs_v4_issued_layout_sync_file(fd) < 0 ? -errno : 0;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (linkat(dirfd, temp_name, dirfd, final_name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	return reffs_v4_issued_layout_sync_directory(dirfd) < 0 ? -errno : 0;
}
