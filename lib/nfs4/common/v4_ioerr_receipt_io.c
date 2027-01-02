/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nfs4/v4_ioerr_receipt_io.h"

static const char hex[] = "0123456789abcdef";

static bool basename_valid(const char *name)
{
	if (!name || !*name || !strcmp(name, ".") || !strcmp(name, ".."))
		return false;
	size_t length = strnlen(name, 256);
	return length < 256 && !strchr(name, '/');
}

static void name_from_bytes(const uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN],
			    char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN])
{
	memcpy(name, "ioerr-", 6);
	for (unsigned int i = 0; i < 32; i++) {
		name[6 + i * 2] = hex[bytes[128 + i] >> 4];
		name[7 + i * 2] = hex[bytes[128 + i] & 15];
	}
	memcpy(name + 70, ".rec", 4);
	name[74] = '\0';
}

int reffs_v4_ioerr_receipt_name_from_seal(const uint8_t seal[32], char *name,
					  size_t capacity)
{
	char computed[REFFS_V4_IOERR_RECEIPT_NAME_LEN];

	if (!seal || !name)
		return -EINVAL;
	if (capacity < sizeof(computed))
		return -ENOSPC;
	memcpy(computed, "ioerr-", 6);
	for (unsigned int i = 0; i < 32; i++) {
		computed[6 + i * 2] = hex[seal[i] >> 4];
		computed[7 + i * 2] = hex[seal[i] & 15];
	}
	memcpy(computed + 70, ".rec", 4);
	computed[74] = '\0';
	memcpy(name, computed, sizeof(computed));
	return 0;
}

int reffs_v4_ioerr_receipt_name(const struct reffs_v4_ioerr_receipt *receipt,
				char *name, size_t capacity)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN];
	char computed[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	int ret;

	if (!receipt || !name)
		return -EINVAL;
	if (capacity < sizeof(computed))
		return -ENOSPC;
	ret = reffs_v4_ioerr_receipt_encode(receipt, bytes, sizeof(bytes));
	if (ret)
		return ret;
	name_from_bytes(bytes, computed);
	memcpy(name, computed, sizeof(computed));
	return 0;
}

__attribute__((weak)) int reffs_v4_ioerr_receipt_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_ioerr_receipt_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static int read_exact(int fd, uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN])
{
	size_t done = 0;

	while (done < REFFS_V4_IOERR_RECEIPT_LEN) {
		ssize_t n = read(fd, bytes + done,
				 REFFS_V4_IOERR_RECEIPT_LEN - done);
		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? -errno : -EBADMSG;
	}
	uint8_t extra;
	ssize_t n;
	do {
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	return n == 0 ? 0 : n < 0 ? -errno : -EBADMSG;
}

int reffs_v4_ioerr_receipt_read_at(int dirfd, const char *name,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   struct reffs_v4_ioerr_receipt *receipt)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN];
	struct reffs_v4_ioerr_receipt decoded;
	char computed[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	struct stat before, after;
	int fd, ret;

	if (dirfd < 0 || !basename_valid(name) || !store_id || !super_id ||
	    !file_id || !inode_no || !receipt)
		return -EINVAL;
	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size != REFFS_V4_IOERR_RECEIPT_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	ret = read_exact(fd, bytes);
	if (ret)
		goto out;
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_ioerr_receipt_decode(bytes, sizeof(bytes), &decoded);
	if (ret)
		goto out;
	name_from_bytes(bytes, computed);
	if (strcmp(name, computed) || memcmp(decoded.store_id, store_id, 16) ||
	    memcmp(decoded.super_id, super_id, 16) ||
	    memcmp(decoded.file_id, file_id, 16) ||
	    decoded.inode_no != inode_no) {
		ret = -EBADMSG;
		goto out;
	}
	if (close(fd) < 0)
		return -errno;
	*receipt = decoded;
	return 0;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;
}

static int sync_existing(int dirfd, const char *name,
			 const struct reffs_v4_ioerr_receipt *receipt,
			 const uint8_t expected[REFFS_V4_IOERR_RECEIPT_LEN])
{
	struct reffs_v4_ioerr_receipt actual;
	uint8_t encoded[REFFS_V4_IOERR_RECEIPT_LEN];
	int fd, ret;

	ret = reffs_v4_ioerr_receipt_read_at(dirfd, name, receipt->store_id,
					     receipt->super_id,
					     receipt->file_id,
					     receipt->inode_no, &actual);
	if (ret)
		return ret;
	ret = reffs_v4_ioerr_receipt_encode(&actual, encoded, sizeof(encoded));
	if (ret || memcmp(encoded, expected, sizeof(encoded)))
		return -EBADMSG;
	fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	ret = reffs_v4_ioerr_receipt_sync_file(fd) < 0 ? -errno : 0;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_ioerr_receipt_sync_directory(dirfd) < 0 ? -errno : 0;
}

int reffs_v4_ioerr_receipt_publish_at(
	int dirfd, const char *temp_name,
	const struct reffs_v4_ioerr_receipt *receipt, bool *linked)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN];
	char final_name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	struct stat existing;
	size_t done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !receipt || !linked)
		return -EINVAL;
	ret = reffs_v4_ioerr_receipt_encode(receipt, bytes, sizeof(bytes));
	if (ret)
		return ret;
	name_from_bytes(bytes, final_name);
	if (!strcmp(temp_name, final_name))
		return -EINVAL;
	if (fstatat(dirfd, final_name, &existing, AT_SYMLINK_NOFOLLOW) == 0)
		return sync_existing(dirfd, final_name, receipt, bytes);
	if (errno != ENOENT)
		return -errno;
	fd = openat(dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (done < sizeof(bytes)) {
		ssize_t n = write(fd, bytes + done, sizeof(bytes) - done);
		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		goto out;
	}
	ret = reffs_v4_ioerr_receipt_sync_file(fd) < 0 ? -errno : 0;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret; /* preserve the temp bytes for explicit disposition */
	if (linkat(dirfd, temp_name, dirfd, final_name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	return reffs_v4_ioerr_receipt_sync_directory(dirfd) < 0 ? -errno : 0;
}

int reffs_v4_ioerr_receipt_scan_at(int dirfd, const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   struct reffs_v4_ioerr_receipt *out,
				   size_t capacity, size_t *count)
{
	struct reffs_v4_ioerr_receipt *staged = NULL;
	struct dirent *entry;
	DIR *directory;
	size_t found = 0;
	int fd, ret = 0;

	if (dirfd < 0 || !store_id || !super_id || !file_id || !inode_no ||
	    !count || (capacity && !out))
		return -EINVAL;
	if (capacity > SIZE_MAX / sizeof(*staged))
		return -EOVERFLOW;
	if (capacity) {
		staged = calloc(capacity, sizeof(*staged));
		if (!staged)
			return -ENOMEM;
	}
	/* An independent file description avoids changing the caller's offset. */
	fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		ret = -errno;
		goto out_free;
	}
	directory = fdopendir(fd);
	if (!directory) {
		ret = -errno;
		close(fd);
		goto out_free;
	}
	for (;;) {
		errno = 0;
		entry = readdir(directory);
		if (!entry) {
			if (errno)
				ret = -errno;
			break;
		}
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		if (found == capacity) {
			ret = -ENOSPC;
			break;
		}
		ret = reffs_v4_ioerr_receipt_read_at(dirfd, entry->d_name,
						     store_id, super_id,
						     file_id, inode_no,
						     &staged[found]);
		if (ret)
			break;
		found++;
	}
	if (closedir(directory) < 0 && !ret)
		ret = -errno;
	if (!ret) {
		if (found)
			memcpy(out, staged, found * sizeof(*staged));
		*count = found;
	}
out_free:
	free(staged);
	return ret;
}
