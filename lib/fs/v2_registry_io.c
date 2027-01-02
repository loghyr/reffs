/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/v2_registry_io.h"

#define REGISTRY_NAME "superblocks.registry"
#define REGISTRY_MIN_LEN \
	(REFFS_V2_REGISTRY_HEADER_LEN + REFFS_V2_REGISTRY_SEAL_LEN)
#define REGISTRY_MAX_LEN                 \
	(REGISTRY_MIN_LEN +              \
	 REFFS_V2_REGISTRY_MAX_ENTRIES * \
		 (REFFS_V2_REGISTRY_ENTRY_LEN + REFFS_V2_REGISTRY_REF_LEN))

int reffs_v2_registry_read_join_at(
	int dirfd, struct sb_registry_entry *entries_out,
	struct reffs_v2_registry_policy_ref *refs_out, size_t capacity,
	uint32_t *count_out, uint32_t *next_id_out)
{
	struct stat before, after;
	uint8_t *bytes = NULL, extra;
	size_t size, done = 0;
	ssize_t n;
	int fd, ret = 0;

	if (dirfd < 0 || !count_out || !next_id_out)
		return -EINVAL;
	fd = openat(dirfd, REGISTRY_NAME,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) || before.st_size < REGISTRY_MIN_LEN ||
	    before.st_size > REGISTRY_MAX_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	size = (size_t)before.st_size;
	bytes = malloc(size);
	if (!bytes) {
		ret = -ENOMEM;
		goto out;
	}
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
	if (!ret)
		ret = reffs_v2_registry_join_policies_at(dirfd, bytes, size,
							 entries_out, refs_out,
							 capacity, count_out,
							 next_id_out);
	free(bytes);
	return ret;
}
