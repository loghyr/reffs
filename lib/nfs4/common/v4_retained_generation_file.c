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

#include "nfs4/v4_retained_generation_file.h"

__attribute__((weak)) int reffs_v4_retained_generation_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_retained_generation_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, NAME_MAX + 1) <= NAME_MAX && !strchr(name, '/');
}

int reffs_v4_retained_generation_name(
	const uint8_t generation_id[16],
	char name[REFFS_V4_RETAINED_GENERATION_NAME_LEN])
{
	static const char hex[] = "0123456789abcdef";
	uint8_t any = 0;

	if (!generation_id || !name)
		return -EINVAL;
	for (unsigned int i = 0; i < 16; i++)
		any |= generation_id[i];
	if (!any)
		return -EINVAL;
	memcpy(name, "generation-", 11);
	for (unsigned int i = 0; i < 16; i++) {
		name[11 + i * 2] = hex[generation_id[i] >> 4];
		name[12 + i * 2] = hex[generation_id[i] & 15];
	}
	name[43] = '\0';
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

static const uint8_t *
selected_id(const struct reffs_v4_retained_manifest *manifest, uint64_t index,
	    enum reffs_v4_retained_generation_role role)
{
	const struct reffs_v4_retained_row *row;
	uint32_t left = 0, right = manifest->count;

	while (left < right) {
		uint32_t mid = left + (right - left) / 2;

		if (manifest->rows[mid].index < index)
			left = mid + 1;
		else
			right = mid;
	}
	if (left == manifest->count || manifest->rows[left].index != index)
		return NULL;
	row = &manifest->rows[left];
	return role == REFFS_V4_RETAINED_VISIBLE   ? row->visible_id :
	       role == REFFS_V4_RETAINED_SUCCESSOR ? row->successor_id :
						     row->predecessor_id;
}

int reffs_v4_retained_generation_read_join_at(
	int dirfd, const struct reffs_v4_retained_manifest *manifest,
	uint64_t index, enum reffs_v4_retained_generation_role role,
	uint8_t **bytes, size_t *length,
	struct reffs_v4_retained_generation *result)
{
	uint8_t *loaded = NULL;
	const uint8_t *id;
	struct reffs_v4_retained_generation decoded;
	char name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	size_t loaded_len = 0;
	int ret;

	if (dirfd < 0 || !manifest || !bytes || !length || !result ||
	    manifest->count > REFFS_V4_RETAINED_MAX_ROWS ||
	    index >= manifest->high_water || role < REFFS_V4_RETAINED_VISIBLE ||
	    role > REFFS_V4_RETAINED_PREDECESSOR)
		return -EINVAL;
	id = selected_id(manifest, index, role);
	if (!id)
		return -ENOENT;
	ret = reffs_v4_retained_generation_name(id, name);
	if (ret)
		return ret == -EINVAL ? -ENOENT : ret;
	ret = read_regular_at(dirfd, name,
			      REFFS_V4_RETAINED_GENERATION_HEADER_LEN + 1 +
				      REFFS_V4_RETAINED_GENERATION_SEAL_LEN,
			      REFFS_V4_RETAINED_GENERATION_MAX_LEN, &loaded,
			      &loaded_len);
	if (ret == -ENOENT)
		return -EBADMSG;
	if (ret)
		return ret;
	ret = reffs_v4_retained_generation_join(manifest, index, role, loaded,
						loaded_len, &decoded);
	if (ret) {
		free(loaded);
		return ret;
	}
	*bytes = loaded;
	*length = loaded_len;
	*result = decoded;
	return 0;
}

static int sync_existing(int dirfd, const char *name, const uint8_t *expected,
			 size_t length)
{
	uint8_t *stored = NULL;
	size_t stored_len = 0;
	int fd, ret;

	ret = read_regular_at(dirfd, name, length, length, &stored,
			      &stored_len);
	if (ret)
		return ret;
	ret = stored_len == length && !memcmp(stored, expected, length) ?
		      0 :
		      -EBADMSG;
	free(stored);
	if (ret)
		return ret;
	fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	ret = reffs_v4_retained_generation_sync_file(fd) < 0 ? -errno : 0;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_retained_generation_sync_directory(dirfd) < 0 ? -errno :
									0;
}

int reffs_v4_retained_generation_publish_at(int dirfd, const char *temp_name,
					    const uint8_t *bytes, size_t length,
					    bool *linked)
{
	struct reffs_v4_retained_generation decoded;
	uint8_t *stored = NULL;
	struct stat existing;
	char name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	size_t stored_len = 0, done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !bytes || !linked)
		return -EINVAL;
	ret = reffs_v4_retained_generation_decode(bytes, length, &decoded);
	if (ret)
		return ret;
	ret = reffs_v4_retained_generation_name(decoded.generation_id, name);
	if (ret)
		return ret;
	if (!strcmp(temp_name, name))
		return -EINVAL;
	if (fstatat(dirfd, name, &existing, AT_SYMLINK_NOFOLLOW) == 0)
		return sync_existing(dirfd, name, bytes, length);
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
	ret = reffs_v4_retained_generation_sync_file(fd) < 0 ? -errno : 0;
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
	ret = reffs_v4_retained_generation_sync_directory(dirfd) < 0 ? -errno :
								       0;
	if (ret)
		return ret;
	ret = read_regular_at(dirfd, name, length, length, &stored,
			      &stored_len);
	if (ret)
		return ret;
	ret = stored_len == length && !memcmp(stored, bytes, length) ? 0 :
								       -EBADMSG;
	free(stored);
	return ret;
}
