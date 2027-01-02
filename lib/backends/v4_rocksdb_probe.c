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
#include <stdlib.h>
#include <string.h>

#include <rocksdb/c.h>

#include "reffs/v4_rocksdb_probe.h"

static int compare_serials(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left;
	uint64_t b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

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

	if (!path || !names || !key || !out || !name_count || name_count > 7 ||
	    !expected_length)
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
	db = rocksdb_open_for_read_only_column_families(
		opts, path, name_count, names, cf_opts, handles, 0, &err);
	if (err || !db) {
		ret = -EIO;
		goto out;
	}
	value = rocksdb_get_cf(db, ropts, handles[name_count - 1], key,
			       key_length, &length, &err);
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
	const char *state_dir, uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	static const char *names[] = {
		"default",
		"registry",
		"clients",
		"incarnations",
		REFFS_V4_ROCKSDB_NS_FAMILY,
	};
	char path[PATH_MAX];
	int n;

	if (!state_dir || !out || !*state_dir)
		return -EINVAL;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return probe_existing_binding(path, names, 5, REFFS_V4_ROCKSDB_NS_KEY,
				      sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, out,
				      REFFS_V4_ROCKSDB_BINDING_LEN);
}

int reffs_v4_rocksdb_birth_index_probe_offline(
	const char *state_dir, const uint8_t birth_id[16],
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN])
{
	static const char *names[] = {
		"default",
		"registry",
		"clients",
		"incarnations",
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
	return probe_existing_binding(path, names, 5, (const char *)key,
				      sizeof(key), out,
				      REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN);
}

static int birth_index_inventory_probe_offline(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records, struct reffs_v4_rocksdb_birth_index *records,
	size_t *count_out, struct reffs_v4_rocksdb_birth_counter *counter_out)
{
	static const char *const names[] = {
		"default",
		"registry",
		"clients",
		"incarnations",
		REFFS_V4_ROCKSDB_NS_FAMILY,
	};
	rocksdb_column_family_handle_t *handles[5] = { 0 };
	const rocksdb_options_t *cf_opts[5];
	rocksdb_options_t *opts = NULL;
	rocksdb_readoptions_t *ropts = NULL;
	rocksdb_iterator_t *it = NULL;
	const rocksdb_snapshot_t *snapshot = NULL;
	struct reffs_v4_rocksdb_birth_index *staged = NULL;
	uint64_t *serials = NULL;
	rocksdb_t *db = NULL;
	char **listed = NULL;
	char *err = NULL;
	char path[PATH_MAX];
	uint8_t binding[REFFS_V4_ROCKSDB_BINDING_LEN];
	struct reffs_v4_rocksdb_birth_counter staged_counter = { 0 };
	size_t listed_count = 0, count = 0;
	bool seen[5] = { false };
	int n, ret;

	if (!state_dir || !*state_dir || !expected_binding || !max_records ||
	    !records || !count_out)
		return -EINVAL;
	if (max_records > SIZE_MAX / sizeof(*staged) ||
	    max_records > SIZE_MAX / sizeof(*serials))
		return -E2BIG;
	ret = reffs_v4_rocksdb_binding_encode(expected_binding, binding);
	if (ret)
		return ret;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	staged = calloc(max_records, sizeof(*staged));
	serials = calloc(max_records, sizeof(*serials));
	opts = rocksdb_options_create();
	ropts = rocksdb_readoptions_create();
	if (!staged || !serials || !opts || !ropts) {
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
	if (listed_count != 5) {
		ret = -EBADMSG;
		goto out;
	}
	for (size_t i = 0; i < listed_count; i++) {
		bool found = false;

		for (size_t j = 0; j < 5; j++) {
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
	for (size_t i = 0; i < 5; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_for_read_only_column_families(
		opts, path, 5, names, cf_opts, handles, 0, &err);
	if (err || !db) {
		ret = -EIO;
		goto out;
	}
	snapshot = rocksdb_create_snapshot(db);
	if (!snapshot) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_readoptions_set_snapshot(ropts, snapshot);
	it = rocksdb_create_iterator_cf(db, ropts, handles[4]);
	if (!it) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_iter_seek_to_first(it);
	if (!rocksdb_iter_valid(it)) {
		ret = -EBADMSG;
		goto check_iter_error;
	}
	{
		size_t key_length, value_length;
		const char *key = rocksdb_iter_key(it, &key_length);
		const char *value = rocksdb_iter_value(it, &value_length);

		if (key_length != sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1 ||
		    memcmp(key, REFFS_V4_ROCKSDB_NS_KEY, key_length) ||
		    value_length != sizeof(binding) ||
		    memcmp(value, binding, sizeof(binding))) {
			ret = -EBADMSG;
			goto check_iter_error;
		}
	}
	rocksdb_iter_next(it);
	if (counter_out) {
		size_t key_length, value_length;
		const char *key, *value;

		if (!rocksdb_iter_valid(it)) {
			ret = -EBADMSG;
			goto check_iter_error;
		}
		key = rocksdb_iter_key(it, &key_length);
		value = rocksdb_iter_value(it, &value_length);
		if (key_length !=
			    sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1 ||
		    memcmp(key, REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			   key_length) ||
		    reffs_v4_rocksdb_birth_counter_decode(
			    (const uint8_t *)value, value_length,
			    &staged_counter) ||
		    memcmp(staged_counter.store_id, expected_binding->store_id,
			   16)) {
			ret = -EBADMSG;
			goto check_iter_error;
		}
		rocksdb_iter_next(it);
	}
	while (rocksdb_iter_valid(it)) {
		uint8_t key_birth_id[16];
		size_t key_length, value_length;
		const char *key = rocksdb_iter_key(it, &key_length);
		const char *value = rocksdb_iter_value(it, &value_length);

		if (count == max_records) {
			ret = -E2BIG;
			goto check_iter_error;
		}
		ret = reffs_v4_rocksdb_birth_index_key_decode(
			(const uint8_t *)key, key_length, key_birth_id);
		if (ret || value_length != REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN) {
			ret = -EBADMSG;
			goto check_iter_error;
		}
		ret = reffs_v4_rocksdb_birth_index_decode(
			(const uint8_t *)value, value_length, &staged[count]);
		if (ret || memcmp(staged[count].birth_id, key_birth_id, 16) ||
		    memcmp(staged[count].store_id, expected_binding->store_id,
			   16) ||
		    (counter_out && staged[count].allocation_serial >
					    staged_counter.high_water) ||
		    (count && memcmp(staged[count - 1].birth_id, key_birth_id,
				     16) >= 0)) {
			ret = -EBADMSG;
			goto check_iter_error;
		}
		serials[count] = staged[count].allocation_serial;
		count++;
		rocksdb_iter_next(it);
	}
	ret = 0;
check_iter_error:
	rocksdb_iter_get_error(it, &err);
	if (err)
		ret = -EIO;
	if (!ret) {
		qsort(serials, count, sizeof(*serials), compare_serials);
		for (size_t i = 1; i < count; i++) {
			if (serials[i] == serials[i - 1]) {
				ret = -EBADMSG;
				break;
			}
		}
	}
	if (!ret) {
		memcpy(records, staged, count * sizeof(*records));
		*count_out = count;
		if (counter_out)
			*counter_out = staged_counter;
	}
out:
	if (it)
		rocksdb_iter_destroy(it);
	if (snapshot)
		rocksdb_release_snapshot(db, snapshot);
	if (listed)
		rocksdb_list_column_families_destroy(listed, listed_count);
	if (err)
		rocksdb_free(err);
	for (size_t i = 0; i < 5; i++)
		if (handles[i])
			rocksdb_column_family_handle_destroy(handles[i]);
	if (db)
		rocksdb_close(db);
	if (ropts)
		rocksdb_readoptions_destroy(ropts);
	if (opts)
		rocksdb_options_destroy(opts);
	free(staged);
	free(serials);
	return ret;
}

int reffs_v4_rocksdb_birth_index_inventory_probe_offline(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records, struct reffs_v4_rocksdb_birth_index *records,
	size_t *count_out)
{
	return birth_index_inventory_probe_offline(state_dir, expected_binding,
						   max_records, records,
						   count_out, NULL);
}

int reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records, struct reffs_v4_rocksdb_birth_index *records,
	size_t *count_out, struct reffs_v4_rocksdb_birth_counter *counter_out)
{
	if (!counter_out)
		return -EINVAL;
	return birth_index_inventory_probe_offline(state_dir, expected_binding,
						   max_records, records,
						   count_out, counter_out);
}

int reffs_v4_rocksdb_sb_probe_offline(
	const char *backend_path, uint64_t sb_id,
	uint8_t out[REFFS_V4_ROCKSDB_SB_BINDING_LEN])
{
	static const char *names[] = {
		"default",
		"inodes",
		"dirs",
		"symlinks",
		"layouts",
		"chunks",
		REFFS_V4_ROCKSDB_SB_FAMILY,
	};
	char path[PATH_MAX];
	int n;

	if (!backend_path || !out || !*backend_path || !sb_id)
		return -EINVAL;
	n = snprintf(path, sizeof(path), "%s/sb_%" PRIu64 "/md.rocksdb",
		     backend_path, sb_id);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	return probe_existing_binding(path, names, 7, REFFS_V4_ROCKSDB_SB_KEY,
				      sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, out,
				      REFFS_V4_ROCKSDB_SB_BINDING_LEN);
}

int reffs_v4_rocksdb_birth_probe_offline(const char *backend_path,
					 uint64_t sb_id, uint64_t inode_no,
					 uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN])
{
	static const char *names[] = {
		"default",
		"inodes",
		"dirs",
		"symlinks",
		"layouts",
		"chunks",
		REFFS_V4_ROCKSDB_SB_FAMILY,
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
				      sizeof(key), out,
				      REFFS_V4_ROCKSDB_BIRTH_LEN);
}
