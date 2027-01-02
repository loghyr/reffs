/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/sha.h>

#include "nfs4/v4_cold_file.h"
#include "nfs4/v4_generation_codec.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_manifest_codec.h"

static void object_name(const uint8_t digest[32], char name[69])
{
	static const char hex[] = "0123456789abcdef";

	memcpy(name, "obj-", 4);
	for (unsigned int i = 0; i < 32; i++) {
		name[4 + i * 2] = hex[digest[i] >> 4];
		name[5 + i * 2] = hex[digest[i] & 15];
	}
	name[68] = '\0';
}

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, NAME_MAX + 1) <= NAME_MAX && !strchr(name, '/');
}

static int read_regular_at(int dirfd, const char *name, size_t minimum,
			   size_t maximum, const uint8_t **bytes,
			   size_t *length)
{
	struct stat before, after;
	uint8_t *buffer = NULL, extra;
	size_t size, done = 0;
	int fd, ret = 0;
	ssize_t n;

	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) || before.st_size < (off_t)minimum ||
	    before.st_size > (off_t)maximum) {
		ret = -EBADMSG;
		goto out;
	}
	size = (size_t)before.st_size;
	buffer = malloc(size);
	if (!buffer) {
		ret = -ENOMEM;
		goto out;
	}
	while (done < size) {
		n = read(fd, buffer + done, size - done);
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
	    before.st_size != after.st_size) {
		ret = -EBADMSG;
		goto out;
	}
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret) {
		free(buffer);
		return ret;
	}
	*bytes = buffer;
	*length = size;
	return 0;
}

int reffs_v4_cold_file_fetch(void *context, uint64_t index,
			     uint64_t generation_id, const uint8_t digest[32],
			     const uint8_t **bytes, size_t *length)
{
	const struct reffs_v4_cold_file_context *file = context;
	char name[69];

	if (!file || file->dirfd < 0 || !generation_id || !digest || !bytes ||
	    !length)
		return -EINVAL;
	(void)index; /* exact index and generation are checked by the join */
	object_name(digest, name);
	return read_regular_at(file->dirfd, name,
			       REFFS_V4_GENERATION_HEADER_LEN + 1 +
				       REFFS_V4_GENERATION_SEAL_LEN,
			       REFFS_V4_GENERATION_MAX_LEN, bytes, length);
}

int reffs_v4_cold_file_read_slot_at(int dirfd, const char *name,
				    const uint8_t **bytes, size_t *length)
{
	if (dirfd < 0 || !name || !*name || !strcmp(name, ".") ||
	    !strcmp(name, "..") || strnlen(name, NAME_MAX + 1) > NAME_MAX ||
	    strchr(name, '/') || !bytes || !length)
		return -EINVAL;
	return read_regular_at(dirfd, name,
			       REFFS_V4_MANIFEST_HEADER_LEN +
				       REFFS_V4_MANIFEST_SEAL_LEN,
			       REFFS_V4_MANIFEST_MAX_LEN, bytes, length);
}

static int cold_file_join_phase_at(int dirfd, const char *inode_name,
				   const char *slot_name0,
				   const char *slot_name1,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   uint64_t inode_no,
				   struct reffs_v4_inode_record *inode_result,
				   struct reffs_v4_manifest **result,
				   unsigned int *selected_slot, uint16_t phase)
{
	const char *names[2] = { slot_name0, slot_name1 };
	struct reffs_v4_cold_slot slots[2] = { 0 };
	struct reffs_v4_cold_file_context context = { .dirfd = dirfd };
	struct reffs_v4_inode_record inode;
	struct reffs_v4_manifest *selected = NULL;
	unsigned int winner;
	int ret;

	if (dirfd < 0 || !inode_name || !slot_name0 || !slot_name1 ||
	    !strcmp(inode_name, slot_name0) ||
	    !strcmp(inode_name, slot_name1) ||
	    !strcmp(slot_name0, slot_name1) || !store_id || !super_id ||
	    !inode_no || !inode_result || !result || !selected_slot)
		return -EINVAL;
	ret = reffs_v4_inode_read_at(dirfd, inode_name, store_id, super_id,
				     inode_no, &inode);
	if (ret)
		return ret;
	if (inode.phase != phase)
		return -EACCES;
	for (unsigned int i = 0; i < 2; i++) {
		ret = reffs_v4_cold_file_read_slot_at(
			dirfd, names[i], &slots[i].bytes, &slots[i].length);
		if (ret == -ENOENT)
			continue;
		if (ret)
			goto out;
	}
	if (phase == REFFS_V4_INODE_PREPARING)
		ret = reffs_v4_cold_preparing_validate_stream(
			&inode, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &selected, &winner);
	else
		ret = reffs_v4_cold_inode_join_stream(
			&inode, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &selected, &winner);
	/* A present inode in the requested phase requires a complete root.
	 * Missing slots or objects are damaged-root cases, not new files. */
	if (ret == -ENOENT)
		ret = -EBADMSG;
	if (!ret) {
		*inode_result = inode;
		*result = selected;
		*selected_slot = winner;
	}
out:
	for (unsigned int i = 0; i < 2; i++)
		reffs_v4_cold_file_release(&context, slots[i].bytes,
					   slots[i].length);
	return ret;
}

int reffs_v4_cold_file_join_at(int dirfd, const char *inode_name,
			       const char *slot_name0, const char *slot_name1,
			       const uint8_t store_id[16],
			       const uint8_t super_id[16], uint64_t inode_no,
			       struct reffs_v4_inode_record *inode_result,
			       struct reffs_v4_manifest **result,
			       unsigned int *selected_slot)
{
	return cold_file_join_phase_at(dirfd, inode_name, slot_name0,
				       slot_name1, store_id, super_id, inode_no,
				       inode_result, result, selected_slot,
				       REFFS_V4_INODE_ENABLED);
}

int reffs_v4_cold_file_validate_preparing_at(
	int dirfd, const char *inode_name, const char *slot_name0,
	const char *slot_name1, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_manifest **result, unsigned int *selected_slot)
{
	return cold_file_join_phase_at(dirfd, inode_name, slot_name0,
				       slot_name1, store_id, super_id, inode_no,
				       inode_result, result, selected_slot,
				       REFFS_V4_INODE_PREPARING);
}

void reffs_v4_cold_file_release(void *context, const uint8_t *bytes,
				size_t length)
{
	(void)context;
	(void)length;
	free((void *)bytes);
}

__attribute__((weak)) int reffs_v4_generation_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_generation_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static int sync_existing_generation(int dirfd, const char *name,
				    const uint8_t *expected, size_t length)
{
	const uint8_t *stored = NULL;
	size_t stored_len = 0;
	int fd, ret;

	ret = read_regular_at(dirfd, name, length, length, &stored,
			      &stored_len);
	if (ret)
		return ret;
	ret = stored_len == length && !memcmp(stored, expected, length) ?
		      0 :
		      -EBADMSG;
	free((void *)stored);
	if (ret)
		return ret;
	fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	ret = reffs_v4_generation_sync_file(fd) < 0 ? -errno : 0;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_generation_sync_directory(dirfd) < 0 ? -errno : 0;
}

int reffs_v4_cold_file_publish_generation_at(int dirfd, const char *temp_name,
					     const uint8_t *bytes,
					     size_t length,
					     uint8_t digest_out[32],
					     bool *linked)
{
	struct reffs_v4_generation decoded;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	char name[69];
	struct stat existing;
	size_t done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !bytes || !digest_out ||
	    !linked)
		return -EINVAL;
	ret = reffs_v4_generation_decode(bytes, length, &decoded);
	if (ret)
		return ret;
	if (!SHA256(bytes, length, digest))
		return -EIO;
	object_name(digest, name);
	if (!strcmp(temp_name, name))
		return -EINVAL;
	if (fstatat(dirfd, name, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
		ret = sync_existing_generation(dirfd, name, bytes, length);
		if (!ret)
			memcpy(digest_out, digest, sizeof(digest));
		return ret;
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
		goto out;
	}
	ret = reffs_v4_generation_sync_file(fd) < 0 ? -errno : 0;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (linkat(dirfd, temp_name, dirfd, name, 0) < 0)
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0) < 0)
		return -errno;
	ret = reffs_v4_generation_sync_directory(dirfd) < 0 ? -errno : 0;
	if (!ret)
		memcpy(digest_out, digest, sizeof(digest));
	return ret;
}

__attribute__((weak)) int reffs_v4_slot_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_slot_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

int reffs_v4_cold_file_publish_initial_slot_at(int dirfd, const char *temp_name,
					       const char *final_name,
					       const uint8_t *bytes,
					       size_t length, bool *linked)
{
	struct reffs_v4_manifest *manifest = NULL;
	const uint8_t *stored = NULL;
	struct stat existing;
	size_t stored_len = 0, done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) ||
	    !basename_valid(final_name) || !strcmp(temp_name, final_name) ||
	    !bytes || !linked)
		return -EINVAL;
	ret = reffs_v4_manifest_decode(bytes, length, &manifest);
	if (ret)
		return ret;
	reffs_v4_manifest_free(manifest);
	if (fstatat(dirfd, final_name, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
		ret = read_regular_at(dirfd, final_name, length, length,
				      &stored, &stored_len);
		if (ret)
			return ret;
		ret = stored_len == length && !memcmp(stored, bytes, length) ?
			      0 :
			      -EBADMSG;
		free((void *)stored);
		if (ret)
			return ret;
		fd = openat(dirfd, final_name,
			    O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (fd < 0)
			return -errno;
		ret = reffs_v4_slot_sync_file(fd) < 0 ? -errno : 0;
		if (close(fd) < 0 && !ret)
			ret = -errno;
		if (ret)
			return ret;
		return reffs_v4_slot_sync_directory(dirfd) < 0 ? -errno : 0;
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
		goto out;
	}
	ret = reffs_v4_slot_sync_file(fd) < 0 ? -errno : 0;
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
	return reffs_v4_slot_sync_directory(dirfd) < 0 ? -errno : 0;
}
