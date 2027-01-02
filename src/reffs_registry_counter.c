/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef HAVE_ROCKSDB
#include <rocksdb/c.h>
#endif

#include "reffs/sb_registry.h"
#include "reffs_registry_counter.h"

#define COUNTER_MAX_ENTRIES 4096u

static int read_exact_at(int fd, void *bytes, size_t length, off_t offset)
{
	unsigned char *p = bytes;
	size_t done = 0;

	while (done < length) {
		ssize_t n = pread(fd, p + done, length - done, offset + done);

		if (n > 0) {
			done += n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? -errno : -EINVAL;
	}
	return 0;
}

static void classify_v1(int dirfd, struct reffs_counter_view *view)
{
	struct sb_registry_header hdr;
	struct stat before, after;
	int fd = openat(dirfd, SB_REGISTRY_FILE,
			O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	int ret;

	if (fd < 0) {
		if (errno != ENOENT) {
			view->v1_state = REFFS_COUNTER_UNREADABLE;
			view->v1_error = -errno;
		}
		return;
	}
	if (fstat(fd, &before)) {
		ret = -errno;
		goto unreadable;
	}
	if (!S_ISREG(before.st_mode) || before.st_size < (off_t)sizeof(hdr))
		goto malformed;
	ret = read_exact_at(fd, &hdr, sizeof(hdr), 0);
	if (ret) {
		if (ret == -EINVAL)
			goto malformed;
		goto unreadable;
	}
	if (hdr.srh_magic != SB_REGISTRY_MAGIC ||
	    hdr.srh_version != SB_REGISTRY_VERSION ||
	    hdr.srh_count > COUNTER_MAX_ENTRIES ||
	    hdr.srh_next_id < SB_REGISTRY_FIRST_ID)
		goto malformed;
	size_t expected =
		sizeof(hdr) +
		(size_t)hdr.srh_count * sizeof(struct sb_registry_entry);

	if (before.st_size != (off_t)expected)
		goto malformed;
	for (uint32_t i = 0; i < hdr.srh_count; i++) {
		struct sb_registry_entry entry;

		ret = read_exact_at(fd, &entry, sizeof(entry),
				    sizeof(hdr) + (off_t)i * sizeof(entry));
		if (ret) {
			if (ret == -EINVAL)
				goto malformed;
			goto unreadable;
		}
		if (entry.sre_id > view->v1_max_recorded_id)
			view->v1_max_recorded_id = entry.sre_id;
	}
	if (fstat(fd, &after)) {
		ret = -errno;
		goto unreadable;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size) {
		ret = -EAGAIN;
		goto unreadable;
	}
	if (close(fd)) {
		view->v1_state = REFFS_COUNTER_UNREADABLE;
		view->v1_error = -errno;
		view->v1_max_recorded_id = 0;
		return;
	}
	view->v1_state = REFFS_COUNTER_VALID;
	view->v1_count = hdr.srh_count;
	view->v1_next_id = hdr.srh_next_id;
	return;

malformed:
	view->v1_state = REFFS_COUNTER_MALFORMED;
	view->v1_max_recorded_id = 0;
	close(fd);
	return;
unreadable:
	view->v1_state = REFFS_COUNTER_UNREADABLE;
	view->v1_error = ret;
	view->v1_max_recorded_id = 0;
	close(fd);
}

#ifdef HAVE_ROCKSDB
static void classify_rocksdb(const char *state_dir,
			     struct reffs_counter_view *view)
{
	/* Keep these names aligned with rocksdb_namespace.c. An unknown
	 * column family makes read-only open fail rather than being ignored. */
	static const char *const names[] = { "default", "registry", "clients",
					     "incarnations" };
	static const char key[] = "sb_registry_header";
	rocksdb_column_family_handle_t *families[4] = { 0 };
	const rocksdb_options_t *family_options[4];
	rocksdb_options_t *options = NULL;
	rocksdb_readoptions_t *read_options = NULL;
	rocksdb_t *db = NULL;
	char path[4096];
	char *error = NULL, *value = NULL;
	size_t length = 0;
	struct stat st;
	int n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);

	if (n < 0 || (size_t)n >= sizeof(path)) {
		view->rocksdb_state = REFFS_COUNTER_UNREADABLE;
		view->rocksdb_error = -ENAMETOOLONG;
		return;
	}
	if (lstat(path, &st)) {
		if (errno != ENOENT) {
			view->rocksdb_state = REFFS_COUNTER_UNREADABLE;
			view->rocksdb_error = -errno;
		}
		return;
	}
	if (!S_ISDIR(st.st_mode)) {
		view->rocksdb_state = REFFS_COUNTER_MALFORMED;
		return;
	}
	options = rocksdb_options_create();
	if (!options) {
		view->rocksdb_state = REFFS_COUNTER_UNREADABLE;
		view->rocksdb_error = -ENOMEM;
		return;
	}
	rocksdb_options_set_create_if_missing(options, 0);
	rocksdb_options_set_create_missing_column_families(options, 0);
	for (size_t i = 0; i < 4; i++)
		family_options[i] = options;
	db = rocksdb_open_for_read_only_column_families(
		options, path, 4, names, family_options, families, 0, &error);
	if (error || !db)
		goto unreadable;
	read_options = rocksdb_readoptions_create();
	if (!read_options)
		goto unreadable;
	value = rocksdb_get_cf(db, read_options, families[0], key,
			       sizeof(key) - 1, &length, &error);
	if (error)
		goto unreadable;
	if (!value)
		goto out;
	if (length != sizeof(struct sb_registry_header)) {
		view->rocksdb_state = REFFS_COUNTER_MALFORMED;
		goto out;
	}
	struct sb_registry_header hdr;

	memcpy(&hdr, value, sizeof(hdr));
	if (hdr.srh_magic != SB_REGISTRY_MAGIC ||
	    hdr.srh_version != SB_REGISTRY_VERSION ||
	    hdr.srh_next_id < SB_REGISTRY_FIRST_ID) {
		view->rocksdb_state = REFFS_COUNTER_MALFORMED;
		goto out;
	}
	view->rocksdb_state = REFFS_COUNTER_VALID;
	view->rocksdb_next_id = hdr.srh_next_id;
	goto out;

unreadable:
	view->rocksdb_state = REFFS_COUNTER_UNREADABLE;
	view->rocksdb_error = -EIO;
out:
	if (error)
		rocksdb_free(error);
	if (value)
		rocksdb_free(value);
	if (read_options)
		rocksdb_readoptions_destroy(read_options);
	for (size_t i = 0; i < 4; i++)
		if (families[i])
			rocksdb_column_family_handle_destroy(families[i]);
	if (db)
		rocksdb_close(db);
	rocksdb_options_destroy(options);
}
#endif

int reffs_registry_counter_classify(const char *state_dir,
				    struct reffs_counter_view *out)
{
	struct reffs_counter_view view = { 0 };
	int dirfd;

	if (!state_dir || !out)
		return -EINVAL;
	dirfd = open(state_dir,
		     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dirfd < 0)
		return -errno;
	classify_v1(dirfd, &view);
	if (close(dirfd))
		return -errno;
#ifdef HAVE_ROCKSDB
	classify_rocksdb(state_dir, &view);
#else
	view.rocksdb_state = REFFS_COUNTER_UNREADABLE;
	view.rocksdb_error = -ENOTSUP;
#endif
	if (view.v1_state == REFFS_COUNTER_VALID) {
		view.v1_behind_entries = view.v1_next_id <=
					 view.v1_max_recorded_id;
		if (view.rocksdb_state == REFFS_COUNTER_VALID) {
			view.rocksdb_behind_entries = view.rocksdb_next_id <=
						      view.v1_max_recorded_id;
			view.counters_diverge = view.v1_next_id !=
						view.rocksdb_next_id;
		}
	}
	*out = view;
	return 0;
}
