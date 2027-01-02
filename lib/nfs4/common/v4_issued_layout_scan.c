/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nfs4/v4_issued_layout_io.h"

static const char hex[] = "0123456789abcdef";

static void file_prefix(const uint8_t file_id[16], char prefix[39])
{
	memcpy(prefix, "grant-", 6);
	for (unsigned int i = 0; i < 16; i++) {
		prefix[6 + i * 2] = hex[file_id[i] >> 4];
		prefix[7 + i * 2] = hex[file_id[i] & 15];
	}
	prefix[38] = '\0';
}

static int serial_from_name(const char *name, uint64_t *serial)
{
	uint64_t value = 0;
	unsigned int digit;

	if (strlen(name) != REFFS_V4_ISSUED_LAYOUT_NAME_LEN - 1 ||
	    name[38] != '-' || memcmp(name + 55, ".rec", 4))
		return -EBADMSG;
	for (unsigned int i = 39; i < 55; i++) {
		if (name[i] >= '0' && name[i] <= '9')
			digit = name[i] - '0';
		else if (name[i] >= 'a' && name[i] <= 'f')
			digit = name[i] - 'a' + 10;
		else
			return -EBADMSG;
		value = (value << 4) | digit;
	}
	if (!value)
		return -EBADMSG;
	*serial = value;
	return 0;
}

static int compare_serial(const void *left, const void *right)
{
	const struct reffs_v4_issued_layout *a = left, *b = right;

	return (a->grant_serial > b->grant_serial) -
	       (a->grant_serial < b->grant_serial);
}

int reffs_v4_issued_layout_scan_at(int dirfd, const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   struct reffs_v4_issued_layout *out,
				   size_t capacity, uint8_t *body_slots,
				   size_t body_bytes, size_t *count)
{
	struct reffs_v4_issued_layout *staged = NULL;
	struct dirent *entry;
	uint8_t *bodies = NULL;
	char prefix[39];
	DIR *directory = NULL;
	size_t found = 0;
	int fd, ret = 0;

	if (dirfd < 0 || !store_id || !super_id || !file_id || !inode_no ||
	    !count || (capacity && (!out || !body_slots)))
		return -EINVAL;
	if (capacity > SIZE_MAX / sizeof(*staged) ||
	    capacity > SIZE_MAX / REFFS_V4_ISSUED_LAYOUT_MAX_BODY)
		return -EOVERFLOW;
	if (body_bytes < capacity * REFFS_V4_ISSUED_LAYOUT_MAX_BODY)
		return -ENOSPC;
	if (capacity) {
		staged = calloc(capacity, sizeof(*staged));
		bodies = malloc(capacity * REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
		if (!staged || !bodies) {
			ret = -ENOMEM;
			goto out;
		}
	}
	file_prefix(file_id, prefix);
	/* A separate description preserves the caller's directory offset. */
	fd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}
	directory = fdopendir(fd);
	if (!directory) {
		ret = -errno;
		close(fd);
		goto out;
	}
	errno = 0;
	while ((entry = readdir(directory))) {
		uint64_t serial;

		if (strncmp(entry->d_name, prefix, 38))
			continue;
		ret = serial_from_name(entry->d_name, &serial);
		if (ret)
			break;
		if (found == capacity) {
			ret = -ENOSPC;
			break;
		}
		ret = reffs_v4_issued_layout_read_at(
			dirfd, entry->d_name, store_id, super_id, file_id,
			inode_no, serial, &staged[found],
			bodies + found * REFFS_V4_ISSUED_LAYOUT_MAX_BODY,
			REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
		if (ret)
			break;
		found++;
		errno = 0;
	}
	if (!ret && errno)
		ret = -errno;
	if (closedir(directory) < 0 && !ret)
		ret = -errno;
	if (ret)
		goto out;
	if (found > 1)
		qsort(staged, found, sizeof(*staged), compare_serial);
	for (size_t i = 1; i < found; i++) {
		if (staged[i - 1].grant_serial == staged[i].grant_serial) {
			ret = -EBADMSG;
			goto out;
		}
	}
	for (size_t i = 0; i < found; i++) {
		uint8_t *slot =
			body_slots + i * REFFS_V4_ISSUED_LAYOUT_MAX_BODY;

		memcpy(slot, staged[i].body, staged[i].body_len);
		staged[i].body = slot;
		out[i] = staged[i];
	}
	*count = found;
out:
	free(bodies);
	free(staged);
	return ret;
}
