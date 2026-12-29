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
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/v4_inode_io.h"

static bool basename_valid(const char *name)
{
	if (!name || !*name || !strcmp(name, ".") || !strcmp(name, ".."))
		return false;
	size_t len = strnlen(name, NAME_MAX + 1);
	return len <= NAME_MAX && !strchr(name, '/');
}

int reffs_v4_inode_read_at(int dirfd, const char *name,
			   const uint8_t store_id[16],
			   const uint8_t super_id[16], uint64_t inode_no,
			   struct reffs_v4_inode_record *record)
{
	if (dirfd < 0 || !basename_valid(name) || !store_id || !super_id ||
	    !inode_no || !record)
		return -EINVAL;
	int fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	struct stat before;
	int ret = 0;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) || before.st_size < REFFS_V4_INODE_MIN_LEN ||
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
	ssize_t n = read(fd, &extra, 1);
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
