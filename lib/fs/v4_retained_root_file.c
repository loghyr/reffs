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
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/v4_inode_io.h"
#include "reffs/v4_retained_root_file.h"

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, NAME_MAX + 1) <= NAME_MAX && !strchr(name, '/');
}

int reffs_v4_retained_manifest_name(
	const uint8_t manifest_id[16],
	char name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN])
{
	static const char hex[] = "0123456789abcdef";
	uint8_t any = 0;

	if (!manifest_id || !name)
		return -EINVAL;
	memcpy(name, "manifest-", sizeof("manifest-") - 1);
	for (size_t i = 0; i < 16; i++) {
		any |= manifest_id[i];
		name[9 + 2 * i] = hex[manifest_id[i] >> 4];
		name[10 + 2 * i] = hex[manifest_id[i] & 15];
	}
	if (!any)
		return -EINVAL;
	name[41] = '\0';
	return 0;
}

static int read_regular_at(int dirfd, const char *name, size_t minimum,
			   size_t maximum, uint8_t **bytes, size_t *length)
{
	struct stat before, after;
	uint8_t *buffer = NULL, extra;
	size_t size, done = 0;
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
	    before.st_size != after.st_size ||
	    before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
	    before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
	    before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
	    before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
		ret = -EBADMSG;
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

static int root_read_at(int dirfd, const char *inode_name,
			const char *current_name, const char *manifest_name,
			const uint8_t store_id[16], const uint8_t super_id[16],
			uint64_t inode_no, uint32_t max_rows,
			struct reffs_v4_inode_record *inode_result,
			struct reffs_v4_retained_manifest **manifest_result)
{
	struct reffs_v4_inode_record inode;
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_retained_current current;
	uint8_t *current_bytes = NULL, *manifest_bytes = NULL;
	size_t current_length = 0, manifest_length = 0;
	char selected_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	size_t maximum;
	int ret;

	if (dirfd < 0 || !basename_valid(inode_name) ||
	    !basename_valid(current_name) ||
	    (manifest_name && !basename_valid(manifest_name)) ||
	    !strcmp(inode_name, current_name) ||
	    (manifest_name && (!strcmp(inode_name, manifest_name) ||
			       !strcmp(current_name, manifest_name))) ||
	    !store_id || !super_id || !inode_no ||
	    max_rows > REFFS_V4_RETAINED_MAX_ROWS || !inode_result ||
	    !manifest_result)
		return -EINVAL;
	ret = reffs_v4_inode_read_at(dirfd, inode_name, store_id, super_id,
				     inode_no, &inode);
	if (ret)
		return ret;
	ret = read_regular_at(dirfd, current_name,
			      REFFS_V4_RETAINED_CURRENT_LEN,
			      REFFS_V4_RETAINED_CURRENT_LEN, &current_bytes,
			      &current_length);
	if (ret)
		goto out;
	if (!manifest_name) {
		ret = reffs_v4_retained_current_decode(
			current_bytes, current_length, &current);
		if (ret)
			goto out;
		ret = reffs_v4_retained_manifest_name(current.manifest_id,
						      selected_name);
		if (ret)
			goto out;
		manifest_name = selected_name;
		if (!strcmp(inode_name, manifest_name)) {
			ret = -EINVAL;
			goto out;
		}
	}
	maximum = REFFS_V4_RETAINED_MANIFEST_HEADER +
		  (size_t)max_rows * REFFS_V4_RETAINED_MANIFEST_ROW +
		  REFFS_V4_RETAINED_MANIFEST_SEAL;
	ret = read_regular_at(dirfd, manifest_name,
			      REFFS_V4_RETAINED_MANIFEST_HEADER +
				      REFFS_V4_RETAINED_MANIFEST_SEAL,
			      maximum, &manifest_bytes, &manifest_length);
	if (ret)
		goto out;
	ret = reffs_v4_retained_root_join(&inode, current_bytes, current_length,
					  manifest_bytes, manifest_length,
					  max_rows, &manifest);
	if (!ret) {
		*inode_result = inode;
		*manifest_result = manifest;
	}
out:
	if (ret == -ENOENT && inode.phase == REFFS_V4_INODE_ENABLED)
		ret = -EBADMSG;
	free(current_bytes);
	free(manifest_bytes);
	return ret;
}

int reffs_v4_retained_root_read_at(
	int dirfd, const char *inode_name, const char *current_name,
	const char *manifest_name, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	if (!manifest_name)
		return -EINVAL;
	return root_read_at(dirfd, inode_name, current_name, manifest_name,
			    store_id, super_id, inode_no, max_rows,
			    inode_result, manifest_result);
}

int reffs_v4_retained_root_select_at(
	int dirfd, const char *inode_name, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result)
{
	return root_read_at(dirfd, inode_name, "CURRENT", NULL, store_id,
			    super_id, inode_no, max_rows, inode_result,
			    manifest_result);
}
