/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include <rocksdb/c.h>

#include "reffs/v4_rocksdb_probe.h"

int reffs_v4_rocksdb_namespace_probe_offline(
	const char *state_dir,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN])
{
	static const char *names[] = {
		"default", "registry", "clients", "incarnations",
		REFFS_V4_ROCKSDB_NS_FAMILY,
	};
	rocksdb_column_family_handle_t *handles[5] = { 0 };
	const rocksdb_options_t *cf_opts[5];
	rocksdb_options_t *opts = NULL;
	rocksdb_readoptions_t *ropts = NULL;
	rocksdb_t *db = NULL;
	char **listed = NULL;
	char path[PATH_MAX], *err = NULL, *value = NULL;
	size_t length = 0, listed_count = 0;
	bool seen[5] = { false };
	int ret, n;

	if (!state_dir || !out || !*state_dir)
		return -EINVAL;
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", state_dir);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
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
	db = rocksdb_open_for_read_only_column_families(opts, path, 5,
		names, cf_opts, handles, 0, &err);
	if (err || !db) {
		ret = -EIO;
		goto out;
	}
	value = rocksdb_get_cf(db, ropts, handles[4],
		REFFS_V4_ROCKSDB_NS_KEY,
		sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, &length, &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	if (!value || length != REFFS_V4_ROCKSDB_BINDING_LEN) {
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
	for (size_t i = 0; i < 5; i++)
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
