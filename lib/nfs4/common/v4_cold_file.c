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

#include "nfs4/v4_cold_file.h"
#include "nfs4/v4_generation_codec.h"
#include "reffs/v4_inode_io.h"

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

static int read_regular_at(int dirfd, const char *name,
			   size_t minimum, size_t maximum,
			   const uint8_t **bytes, size_t *length)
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
	if (!S_ISREG(before.st_mode) ||
	    before.st_size < (off_t)minimum ||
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

	if (!file || file->dirfd < 0 || !generation_id || !digest ||
	    !bytes || !length)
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
		REFFS_V4_MANIFEST_HEADER_LEN + REFFS_V4_MANIFEST_SEAL_LEN,
		REFFS_V4_MANIFEST_MAX_LEN, bytes, length);
}

static int cold_file_join_phase_at(int dirfd, const char *inode_name,
			       const char *slot_name0, const char *slot_name1,
			       const uint8_t store_id[16],
			       const uint8_t super_id[16], uint64_t inode_no,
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
	return cold_file_join_phase_at(dirfd, inode_name, slot_name0, slot_name1,
		store_id, super_id, inode_no, inode_result, result, selected_slot,
		REFFS_V4_INODE_ENABLED);
}

int reffs_v4_cold_file_validate_preparing_at(
	int dirfd, const char *inode_name, const char *slot_name0,
	const char *slot_name1, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_manifest **result, unsigned int *selected_slot)
{
	return cold_file_join_phase_at(dirfd, inode_name, slot_name0, slot_name1,
		store_id, super_id, inode_no, inode_result, result, selected_slot,
		REFFS_V4_INODE_PREPARING);
}

void reffs_v4_cold_file_release(void *context, const uint8_t *bytes,
				 size_t length)
{
	(void)context;
	(void)length;
	free((void *)bytes);
}
