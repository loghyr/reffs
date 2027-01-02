/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rocksdb/c.h>

#include "reffs/v4_rocksdb_probe.h"

#include "rocksdb_keys.h"

struct birth_item {
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t value[REFFS_V4_ROCKSDB_BIRTH_LEN];
};

static const char *const sb_families[] = {
	"default",
	"inodes",
	"dirs",
	"symlinks",
	"layouts",
	"chunks",
	REFFS_V4_ROCKSDB_SB_FAMILY,
};

static int exact_family_set(char **listed, size_t listed_count)
{
	bool seen[7] = { false };

	if (listed_count != 7)
		return -EBADMSG;
	for (size_t i = 0; i < listed_count; i++) {
		bool found = false;

		for (size_t j = 0; j < 7; j++) {
			if (!strcmp(listed[i], sb_families[j]) && !seen[j]) {
				seen[j] = true;
				found = true;
				break;
			}
		}
		if (!found)
			return -EBADMSG;
	}
	return 0;
}

int reffs_v4_rocksdb_birth_inventory_probe_offline(
	const char *backend_path, uint64_t sb_id,
	const uint8_t expected_sb_uuid[16],
	const struct reffs_v4_rocksdb_binding *namespace_record,
	const struct reffs_v4_rocksdb_sb_binding *sb_record,
	uint64_t root_inode_no,
	const struct reffs_v4_rocksdb_expected_birth *expected,
	size_t expected_count, size_t max_records, size_t *checked_count)
{
	rocksdb_column_family_handle_t *handles[7] = { 0 };
	const rocksdb_options_t *cf_opts[7];
	rocksdb_options_t *opts = NULL;
	rocksdb_readoptions_t *ropts = NULL;
	rocksdb_iterator_t *inode_it = NULL, *birth_it = NULL;
	const rocksdb_snapshot_t *snapshot = NULL;
	struct reffs_v4_rocksdb_birth_slice *slices = NULL;
	struct birth_item *items = NULL;
	rocksdb_t *db = NULL;
	char **listed = NULL;
	char *err = NULL;
	char path[PATH_MAX];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	size_t listed_count = 0;
	int n, ret;

	if (!backend_path || !*backend_path || !sb_id || !expected_sb_uuid ||
	    !namespace_record || !sb_record || !root_inode_no || !expected ||
	    !expected_count || !max_records || !checked_count)
		return -EINVAL;
	if (expected_count > max_records ||
	    expected_count > SIZE_MAX / sizeof(*items) ||
	    expected_count > SIZE_MAX / sizeof(*slices))
		return -E2BIG;
	ret = reffs_v4_rocksdb_sb_binding_join(namespace_record, sb_record,
					       sb_id, expected_sb_uuid);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb_record, sb_bytes);
	if (ret)
		return ret;
	n = snprintf(path, sizeof(path), "%s/sb_%" PRIu64 "/md.rocksdb",
		     backend_path, sb_id);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	items = calloc(expected_count, sizeof(*items));
	slices = calloc(expected_count, sizeof(*slices));
	if (!items || !slices) {
		ret = -ENOMEM;
		goto out;
	}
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
	ret = exact_family_set(listed, listed_count);
	if (ret)
		goto out;
	for (size_t i = 0; i < 7; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_for_read_only_column_families(
		opts, path, 7, sb_families, cf_opts, handles, 0, &err);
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
	inode_it = rocksdb_create_iterator_cf(db, ropts, handles[1]);
	birth_it = rocksdb_create_iterator_cf(db, ropts, handles[6]);
	if (!inode_it || !birth_it) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_iter_seek_to_first(inode_it);
	rocksdb_iter_seek_to_first(birth_it);
	if (!rocksdb_iter_valid(birth_it)) {
		ret = -EBADMSG;
		goto check_iter_errors;
	}
	{
		size_t key_len, value_len;
		const char *key = rocksdb_iter_key(birth_it, &key_len);
		const char *value = rocksdb_iter_value(birth_it, &value_len);

		if (key_len != sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1 ||
		    memcmp(key, REFFS_V4_ROCKSDB_SB_KEY, key_len) ||
		    value_len != sizeof(sb_bytes) ||
		    memcmp(value, sb_bytes, sizeof(sb_bytes))) {
			ret = -EBADMSG;
			goto check_iter_errors;
		}
	}
	rocksdb_iter_next(birth_it);
	for (size_t i = 0; i < expected_count; i++) {
		uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
		uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
		size_t key_len, value_len;
		const char *key, *value;

		if (!expected[i].inode_no) {
			ret = -EINVAL;
			goto check_iter_errors;
		}
		if (!rocksdb_iter_valid(inode_it) ||
		    !rocksdb_iter_valid(birth_it)) {
			ret = -EBADMSG;
			goto check_iter_errors;
		}
		rocksdb_key_ino(inode_key, expected[i].inode_no);
		key = rocksdb_iter_key(inode_it, &key_len);
		value = rocksdb_iter_value(inode_it, &value_len);
		if (key_len != sizeof(inode_key) ||
		    memcmp(key, inode_key, sizeof(inode_key)) || !value_len) {
			ret = -EBADMSG;
			goto check_iter_errors;
		}
		ret = reffs_v4_rocksdb_birth_key_encode(expected[i].inode_no,
							birth_key);
		if (ret)
			goto check_iter_errors;
		key = rocksdb_iter_key(birth_it, &key_len);
		value = rocksdb_iter_value(birth_it, &value_len);
		if (key_len != sizeof(birth_key) ||
		    memcmp(key, birth_key, sizeof(birth_key)) ||
		    value_len != REFFS_V4_ROCKSDB_BIRTH_LEN) {
			ret = -EBADMSG;
			goto check_iter_errors;
		}
		memcpy(items[i].key, key, key_len);
		memcpy(items[i].value, value, value_len);
		slices[i] = (struct reffs_v4_rocksdb_birth_slice){
			.key = items[i].key,
			.key_length = sizeof(items[i].key),
			.value = items[i].value,
			.value_length = sizeof(items[i].value),
		};
		rocksdb_iter_next(inode_it);
		rocksdb_iter_next(birth_it);
	}
	ret = rocksdb_iter_valid(inode_it) || rocksdb_iter_valid(birth_it) ?
		      -EBADMSG :
		      0;
check_iter_errors:
	rocksdb_iter_get_error(inode_it, &err);
	if (err) {
		rocksdb_free(err);
		err = NULL;
		ret = -EIO;
	}
	rocksdb_iter_get_error(birth_it, &err);
	if (err) {
		rocksdb_free(err);
		err = NULL;
		ret = -EIO;
	}
	if (!ret)
		ret = reffs_v4_rocksdb_birth_snapshot_check(
			namespace_record, sb_record, sb_id, expected_sb_uuid,
			root_inode_no, expected, expected_count, slices,
			expected_count, max_records, checked_count);
out:
	if (inode_it)
		rocksdb_iter_destroy(inode_it);
	if (birth_it)
		rocksdb_iter_destroy(birth_it);
	if (snapshot)
		rocksdb_release_snapshot(db, snapshot);
	if (listed)
		rocksdb_list_column_families_destroy(listed, listed_count);
	if (err)
		rocksdb_free(err);
	for (size_t i = 0; i < 7; i++)
		if (handles[i])
			rocksdb_column_family_handle_destroy(handles[i]);
	if (db)
		rocksdb_close(db);
	if (ropts)
		rocksdb_readoptions_destroy(ropts);
	if (opts)
		rocksdb_options_destroy(opts);
	free(slices);
	free(items);
	return ret;
}
