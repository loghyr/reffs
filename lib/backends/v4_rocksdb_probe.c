/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <rocksdb/c.h>

#include "reffs/v4_rocksdb_probe.h"

static int probe_existing_binding(const char *path, const char *const *names,
				  size_t name_count, const char *key,
				  size_t key_length, uint8_t *out,
				  size_t expected_length)
{
	rocksdb_column_family_handle_t *handles[7] = { 0 };
	const rocksdb_options_t *cf_opts[7];
	rocksdb_options_t *opts = NULL;
	rocksdb_readoptions_t *ropts = NULL;
	rocksdb_t *db = NULL;
	char **listed = NULL;
	char *err = NULL, *value = NULL;
	size_t length = 0, listed_count = 0;
	bool seen[7] = { false };
	int ret;

	if (!path || !names || !key || !out || !name_count ||
	    name_count > 7 || !expected_length)
		return -EINVAL;
	opts = rocksdb_options_create();
	ropts = rocksdb_readoptions_create();
	if (!opts || !ropts) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_options_set_create_if_missing(opts, 0);
	rocksdb_options_set_create_missing_column_families(opts, 0);
	listed = rocksdb_list_column_families(opts, path, &listed_count, &err);
	if (err || !listed) {
		ret = -EIO;
		goto out;
	}
	if (listed_count != name_count) {
		ret = -EBADMSG;
		goto out;
	}
	for (size_t i = 0; i < listed_count; i++) {
		bool found = false;

		for (size_t j = 0; j < name_count; j++) {
			if (!strcmp(listed[i], names[j]) && !seen[j]) {
				seen[j] = true;
				found = true;
				break;
			}
		}
		if (!found) {
			ret = -EBADMSG;
			goto out;
		}
	}
	for (size_t i = 0; i < name_count; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_for_read_only_column_families(opts, path, name_count,
		names, cf_opts, handles, 0, &err);
	if (err || !db) {
		ret = -EIO;
		goto out;
	}
	value = rocksdb_get_cf(db, ropts, handles[name_count - 1],
		key, key_length, &length, &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	if (!value || length != expected_length) {
		ret = -EBADMSG;
		goto out;
	}
	memcpy(out, value, length);
	ret = 0;
out:
	if (listed)
		rocksdb_list_column_families_destroy(listed, listed_count);
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	for (size_t i = 0; i < name_count; i++)
		if (handles[i])
			rocksdb_column_family_handle_destroy(handles[i]);
	if (db)
		rocksdb_close(db);
	if (ropts)
		rocksdb_readoptions_destroy(ropts);
	if (opts)
		rocksdb_options_destroy(opts);
	return ret;
}

int reffs_v4_rocksdb_namespace_probe_offline(
	const char *state_dir,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	static const char *names[] = {
		"default", "registry", "clients", "incarnations",
		REFFS_V4_ROCKSDB_NS_FAMILY,
	};
	char path[PATH_MAX];
	int n;

	if (!state_dir || !out || !*state_dir)
		return -EINVAL;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return probe_existing_binding(path, names, 5,
		REFFS_V4_ROCKSDB_NS_KEY,
		sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, out,
		REFFS_V4_ROCKSDB_BINDING_LEN);
}

int reffs_v4_rocksdb_birth_index_probe_offline(
	const char *state_dir, const uint8_t birth_id[16],
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN])
{
	static const char *names[] = {
		"default", "registry", "clients", "incarnations",
		REFFS_V4_ROCKSDB_NS_FAMILY,
	};
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	char path[PATH_MAX];
	int n, ret;

	if (!state_dir || !*state_dir || !out)
		return -EINVAL;
	ret = reffs_v4_rocksdb_birth_index_key_encode(birth_id, key);
	if (ret)
		return ret;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return probe_existing_binding(path, names, 5,
		(const char *)key, sizeof(key), out,
		REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN);
}

int reffs_v4_rocksdb_sb_probe_offline(
	const char *backend_path, uint64_t sb_id,
	uint8_t out[REFFS_V4_ROCKSDB_SB_BINDING_LEN])
{
	static const char *names[] = {
		"default", "inodes", "dirs", "symlinks",
		"layouts", "chunks", REFFS_V4_ROCKSDB_SB_FAMILY,
	};
	char path[PATH_MAX];
	int n;

	if (!backend_path || !out || !*backend_path || !sb_id)
		return -EINVAL;
	n = snprintf(path, sizeof(path), "%s/sb_%" PRIu64 "/md.rocksdb",
		backend_path, sb_id);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return probe_existing_binding(path, names, 7,
		REFFS_V4_ROCKSDB_SB_KEY,
		sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, out,
		REFFS_V4_ROCKSDB_SB_BINDING_LEN);
}

int reffs_v4_rocksdb_birth_probe_offline(
	const char *backend_path, uint64_t sb_id, uint64_t inode_no,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN])
{
	static const char *names[] = {
		"default", "inodes", "dirs", "symlinks",
		"layouts", "chunks", REFFS_V4_ROCKSDB_SB_FAMILY,
	};
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	char path[PATH_MAX];
	int n, ret;

	if (!backend_path || !out || !*backend_path || !sb_id || !inode_no)
		return -EINVAL;
	ret = reffs_v4_rocksdb_birth_key_encode(inode_no, key);
	if (ret)
		return ret;
	n = snprintf(path, sizeof(path), "%s/sb_%" PRIu64 "/md.rocksdb",
		backend_path, sb_id);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return probe_existing_binding(path, names, 7, (const char *)key,
		sizeof(key), out, REFFS_V4_ROCKSDB_BIRTH_LEN);
}
