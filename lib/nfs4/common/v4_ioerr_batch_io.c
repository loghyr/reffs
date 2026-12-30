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

#include "nfs4/v4_ioerr_batch_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"

static const char hex[] = "0123456789abcdef";

static bool basename_valid(const char *name)
{
	if (!name || !*name || !strcmp(name, ".") || !strcmp(name, ".."))
		return false;
	return strnlen(name, 256) < 256 && !strchr(name, '/');
}

static void receipt_name(const uint8_t seal[32],
			 char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN])
{
	memcpy(name, "ioerr-", 6);
	for (unsigned int i = 0; i < 32; i++) {
		name[6 + i * 2] = hex[seal[i] >> 4];
		name[7 + i * 2] = hex[seal[i] & 15];
	}
	memcpy(name + 70, ".rec", 4);
	name[74] = '\0';
}

__attribute__((weak)) int reffs_v4_ioerr_batch_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_ioerr_batch_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static int read_exact(int fd, uint8_t *bytes, size_t length)
{
	uint8_t extra;
	size_t done = 0;
	ssize_t n;

	while (done < length) {
		n = read(fd, bytes + done, length - done);
		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? -errno : -EBADMSG;
	}
	do {
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	return n == 0 ? 0 : n < 0 ? -errno : -EBADMSG;
}

static int read_regular_at(int dirfd, const char *name, size_t minimum,
			   size_t maximum, bool sync, uint8_t **result,
			   size_t *result_len)
{
	struct stat before, after;
	uint8_t *bytes = NULL;
	size_t length;
	int fd, ret = 0;

	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) || before.st_size < (off_t)minimum) {
		ret = -EBADMSG;
		goto out;
	}
	if (before.st_size > (off_t)maximum) {
		ret = -EFBIG;
		goto out;
	}
	length = (size_t)before.st_size;
	bytes = malloc(length);
	if (!bytes) {
		ret = -ENOMEM;
		goto out;
	}
	ret = read_exact(fd, bytes, length);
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
	if (sync && reffs_v4_ioerr_batch_sync_file(fd) < 0)
		ret = -errno;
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

static int verify_receipt(int dirfd, const uint8_t seal[32],
			  const struct reffs_v4_ioerr_batch *batch, bool sync)
{
	uint8_t bytes[REFFS_V4_IOERR_RECEIPT_LEN];
	struct reffs_v4_ioerr_receipt receipt;
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	struct stat before, after;
	int fd, ret = 0;

	receipt_name(seal, name);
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
	ret = read_exact(fd, bytes, sizeof(bytes));
	if (ret)
		goto out;
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size || memcmp(bytes + 128, seal, 32)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_ioerr_receipt_decode(bytes, sizeof(bytes), &receipt);
	if (ret)
		goto out;
	if (memcmp(receipt.store_id, batch->store_id, 16) ||
	    memcmp(receipt.super_id, batch->super_id, 16) ||
	    memcmp(receipt.file_id, batch->file_id, 16) ||
	    receipt.inode_no != batch->inode_no) {
		ret = -EBADMSG;
		goto out;
	}
	if (sync && reffs_v4_ioerr_batch_sync_file(fd) < 0)
		ret = -errno;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;
}

static int verify_receipts(int dirfd, const struct reffs_v4_ioerr_batch *batch,
			   bool sync)
{
	int ret;

	for (uint32_t i = 0; i < batch->receipt_count; i++) {
		ret = verify_receipt(dirfd,
				     batch->receipt_seals + (size_t)i * 32,
				     batch, sync);
		if (ret)
			return ret;
	}
	return 0;
}

int reffs_v4_ioerr_batch_read_at(
	int dirfd, const char *name, const uint8_t store_id[16],
	const uint8_t super_id[16], const uint8_t file_id[16],
	uint64_t inode_no, size_t max_bytes, struct reffs_v4_ioerr_batch *batch,
	uint8_t *receipt_seals_out, size_t receipt_capacity)
{
	struct reffs_v4_ioerr_batch staged;
	char expected[REFFS_V4_IOERR_BATCH_NAME_LEN];
	uint8_t *bytes = NULL, *seals = NULL;
	size_t length;
	int ret;

	if (dirfd < 0 || !basename_valid(name) || !store_id || !super_id ||
	    !file_id || !inode_no || !batch ||
	    (receipt_capacity && !receipt_seals_out) ||
	    max_bytes < REFFS_V4_IOERR_BATCH_FIXED_LEN + 32)
		return -EINVAL;
	if (max_bytes > UINT32_MAX)
		max_bytes = UINT32_MAX;
	ret = read_regular_at(dirfd, name, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32,
			      max_bytes, false, &bytes, &length);
	if (ret)
		return ret;
	seals = malloc(length - REFFS_V4_IOERR_BATCH_FIXED_LEN);
	if (!seals) {
		ret = -ENOMEM;
		goto out;
	}
	ret = reffs_v4_ioerr_batch_decode(
		bytes, length, &staged, seals,
		(length - REFFS_V4_IOERR_BATCH_FIXED_LEN) / 32);
	if (ret)
		goto out;
	ret = reffs_v4_ioerr_batch_name(&staged, expected, sizeof(expected));
	if (ret)
		goto out;
	if (strcmp(name, expected) || memcmp(staged.store_id, store_id, 16) ||
	    memcmp(staged.super_id, super_id, 16) ||
	    memcmp(staged.file_id, file_id, 16) ||
	    staged.inode_no != inode_no) {
		ret = -EBADMSG;
		goto out;
	}
	if (receipt_capacity < staged.receipt_count) {
		ret = -ENOSPC;
		goto out;
	}
	ret = verify_receipts(dirfd, &staged, false);
	if (ret)
		goto out;
	memcpy(receipt_seals_out, seals, (size_t)staged.receipt_count * 32);
	staged.receipt_seals = receipt_seals_out;
	*batch = staged;
out:
	free(seals);
	free(bytes);
	return ret;
}

int reffs_v4_ioerr_batch_publish_at(int dirfd, const char *temp_name,
				    const struct reffs_v4_ioerr_batch *batch,
				    size_t max_bytes, bool *linked)
{
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	uint8_t *bytes = NULL, *existing = NULL;
	struct stat statbuf;
	size_t length, existing_len, written;
	size_t done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !batch || !linked ||
	    !batch->receipt_count ||
	    batch->receipt_count >
		    (UINT32_MAX - REFFS_V4_IOERR_BATCH_FIXED_LEN) / 32)
		return -EINVAL;
	if (max_bytes > UINT32_MAX)
		max_bytes = UINT32_MAX;
	length = REFFS_V4_IOERR_BATCH_FIXED_LEN +
		 (size_t)batch->receipt_count * 32;
	if (length > max_bytes)
		return -ENOSPC;
	bytes = malloc(length);
	if (!bytes)
		return -ENOMEM;
	ret = reffs_v4_ioerr_batch_encode(batch, bytes, length, &written);
	if (ret)
		goto out;
	ret = reffs_v4_ioerr_batch_name(batch, name, sizeof(name));
	if (ret)
		goto out;
	if (!strcmp(temp_name, name)) {
		ret = -EINVAL;
		goto out;
	}
	ret = verify_receipts(dirfd, batch, true);
	if (ret)
		goto out;
	if (fstatat(dirfd, name, &statbuf, AT_SYMLINK_NOFOLLOW) == 0) {
		ret = read_regular_at(dirfd, name,
				      REFFS_V4_IOERR_BATCH_FIXED_LEN + 32,
				      max_bytes, true, &existing,
				      &existing_len);
		if (ret)
			goto out;
		ret = existing_len == length &&
				      !memcmp(existing, bytes, length) ?
			      0 :
			      -EBADMSG;
		if (ret)
			goto out;
		ret = reffs_v4_ioerr_batch_sync_directory(dirfd) < 0 ? -errno :
								       0;
		goto out;
	}
	if (errno != ENOENT) {
		ret = -errno;
		goto out;
	}
	fd = openat(dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}
	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);
		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		goto close_temp;
	}
	ret = reffs_v4_ioerr_batch_sync_file(fd) < 0 ? -errno : 0;
close_temp:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		goto out; /* retain temp bytes for explicit disposition */
	if (linkat(dirfd, temp_name, dirfd, name, 0) < 0) {
		ret = -errno;
		goto out;
	}
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0) {
		ret = -errno;
		goto out;
	}
	ret = reffs_v4_ioerr_batch_sync_directory(dirfd) < 0 ? -errno : 0;
out:
	free(existing);
	free(bytes);
	return ret;
}
