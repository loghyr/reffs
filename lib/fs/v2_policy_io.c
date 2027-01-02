/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>

#include "reffs/v2_policy_io.h"

static const char hex[] = "0123456789abcdef";

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, 256) < 256 && !strchr(name, '/');
}

static void name_from_ids(const uint8_t super_id[16],
			  const uint8_t generation_id[16],
			  char name[REFFS_V2_POLICY_NAME_LEN])
{
	memcpy(name, "policy-", 7);
	for (size_t i = 0; i < 16; i++) {
		name[7 + 2 * i] = hex[super_id[i] >> 4];
		name[8 + 2 * i] = hex[super_id[i] & 15];
		name[40 + 2 * i] = hex[generation_id[i] >> 4];
		name[41 + 2 * i] = hex[generation_id[i] & 15];
	}
	name[39] = '-';
	memcpy(name + 72, ".rec", 4);
	name[76] = '\0';
}

int reffs_v2_policy_name(const struct reffs_v2_policy_record *record,
			 char *name, size_t capacity)
{
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	char staged[REFFS_V2_POLICY_NAME_LEN];
	size_t length;
	int ret;

	if (!record || !name)
		return -EINVAL;
	if (capacity < sizeof(staged))
		return -ENOSPC;
	ret = reffs_v2_policy_encode(record, bytes, sizeof(bytes), &length);
	if (ret)
		return ret;
	name_from_ids(record->super_id, record->generation_id, staged);
	memcpy(name, staged, sizeof(staged));
	return 0;
}

__attribute__((weak)) int reffs_v2_policy_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v2_policy_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static int read_regular_at(int dirfd, const char *name,
			   uint8_t bytes[REFFS_V2_POLICY_MAX_LEN],
			   size_t *length, bool sync_file)
{
	struct stat before, after;
	uint8_t extra;
	size_t done = 0, size;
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
	    before.st_size <
		    REFFS_V2_POLICY_HEADER_LEN + REFFS_V2_POLICY_SEAL_LEN ||
	    before.st_size > REFFS_V2_POLICY_MAX_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	size = (size_t)before.st_size;
	while (done < size) {
		n = read(fd, bytes + done, size - done);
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
	if (sync_file && reffs_v2_policy_sync_file(fd) < 0) {
		ret = -errno;
		goto out;
	}
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size) {
		ret = -EBADMSG;
		goto out;
	}
	*length = size;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;
}

int reffs_v2_policy_read_at(int dirfd, const char *name, uint64_t sb_id,
			    const uint8_t super_id[16],
			    const uint8_t generation_id[16],
			    const uint8_t expected_digest[32],
			    struct reffs_v2_policy_record *record)
{
	struct reffs_v2_policy_record staged;
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	char expected[REFFS_V2_POLICY_NAME_LEN];
	size_t length;
	int ret;

	if (dirfd < 0 || !basename_valid(name) || !super_id || !generation_id ||
	    !expected_digest || !record)
		return -EINVAL;
	name_from_ids(super_id, generation_id, expected);
	if (strcmp(name, expected))
		return -EBADMSG;
	ret = read_regular_at(dirfd, name, bytes, &length, false);
	if (ret)
		return ret;
	ret = reffs_v2_policy_decode(bytes, length, sb_id, super_id, &staged);
	if (ret)
		return ret;
	if (memcmp(staged.generation_id, generation_id, 16) ||
	    CRYPTO_memcmp(bytes + length - REFFS_V2_POLICY_SEAL_LEN,
			  expected_digest, REFFS_V2_POLICY_SEAL_LEN))
		return -EBADMSG;
	*record = staged;
	return 0;
}

static int sync_existing(int dirfd, const char *name, const uint8_t *expected,
			 size_t expected_len)
{
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	size_t length;
	int ret;

	ret = read_regular_at(dirfd, name, bytes, &length, true);
	if (ret)
		return ret;
	if (length != expected_len || memcmp(bytes, expected, length))
		return -EBADMSG;
	return reffs_v2_policy_sync_directory(dirfd) < 0 ? -errno : 0;
}

int reffs_v2_policy_publish_at(int dirfd, const char *temp_name,
			       const struct reffs_v2_policy_record *record,
			       bool *linked)
{
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	char final_name[REFFS_V2_POLICY_NAME_LEN];
	struct stat existing;
	size_t length, done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !record || !linked)
		return -EINVAL;
	ret = reffs_v2_policy_encode(record, bytes, sizeof(bytes), &length);
	if (ret)
		return ret;
	name_from_ids(record->super_id, record->generation_id, final_name);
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
		goto close_out;
	}
	ret = reffs_v2_policy_sync_file(fd) < 0 ? -errno : 0;
close_out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret; /* Keep uncertain temporary bytes. */
	if (linkat(dirfd, temp_name, dirfd, final_name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	return reffs_v2_policy_sync_directory(dirfd) < 0 ? -errno : 0;
}
