/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <unistd.h>

#include <check.h>
#include <rocksdb/c.h>

#include "reffs/v4_rocksdb_binding.h"
#include "reffs/v4_rocksdb_birth.h"
#include "reffs/v4_rocksdb_probe.h"
#include "reffs/v4_rocksdb_reservation.h"
#include "reffs/v4_rocksdb_root_inode.h"
#include "reffs/v4_rocksdb_root_inode_v2.h"

static const char *family_names[] = {
	"default",
	"registry",
	"clients",
	"incarnations",
	REFFS_V4_ROCKSDB_NS_FAMILY,
	"unrecognized-extra-family",
};

static const char *sb_family_names[] = {
	"default",
	"inodes",
	"dirs",
	"symlinks",
	"layouts",
	"chunks",
	REFFS_V4_ROCKSDB_SB_FAMILY,
	"unrecognized-extra-family",
};

/* This executable interposes only the RocksDB iterator-error query. All
 * normal calls delegate to the real library; one focused control injects an
 * error after a valid scan to check that staged outputs are not published. */
static bool inject_iter_error;
static unsigned int injected_iter_errors;
static unsigned int inject_iter_error_skip;
static unsigned int iter_error_calls;

void rocksdb_iter_get_error(const rocksdb_iterator_t *it, char **errptr)
{
	void (*real_get_error)(const rocksdb_iterator_t *, char **);

	real_get_error = (void (*)(const rocksdb_iterator_t *, char **))dlsym(
		RTLD_NEXT, "rocksdb_iter_get_error");
	ck_assert(real_get_error != NULL);
	real_get_error(it, errptr);
	iter_error_calls++;
	if (inject_iter_error && iter_error_calls > inject_iter_error_skip &&
	    !*errptr) {
		*errptr = strdup("synthetic iterator error");
		ck_assert_ptr_nonnull(*errptr);
		injected_iter_errors++;
	}
}

static void fixture_delete_key_at(const char *path, const char *const *names,
				  size_t nfamilies, size_t family,
				  const void *key, size_t key_length)
{
	rocksdb_column_family_handle_t *handles[8] = { 0 };
	const rocksdb_options_t *cf_opts[8];
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_writeoptions_t *wopts = rocksdb_writeoptions_create();
	rocksdb_t *db;
	char *err = NULL;

	ck_assert(nfamilies <= 8 && family < nfamilies);
	rocksdb_options_set_create_if_missing(opts, 0);
	rocksdb_options_set_create_missing_column_families(opts, 0);
	rocksdb_writeoptions_set_sync(wopts, 1);
	for (size_t i = 0; i < nfamilies; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_column_families(opts, path, nfamilies, names, cf_opts,
					  handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	rocksdb_delete_cf(db, wopts, handles[family], key, key_length, &err);
	ck_assert_ptr_null(err);
	for (size_t i = 0; i < nfamilies; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_writeoptions_destroy(wopts);
	rocksdb_options_destroy(opts);
}

static void fixture_put_key_at(const char *path, const char *const *names,
			       size_t nfamilies, size_t target_family,
			       const char *key, size_t key_length,
			       const uint8_t *value, size_t length)
{
	rocksdb_column_family_handle_t *handles[8] = { 0 };
	const rocksdb_options_t *cf_opts[8];
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_writeoptions_t *wopts = rocksdb_writeoptions_create();
	rocksdb_t *db;
	char *err = NULL;

	ck_assert(nfamilies >= 4 && nfamilies <= 8);
	ck_assert(target_family < nfamilies);
	rocksdb_options_set_create_if_missing(opts, 1);
	rocksdb_options_set_create_missing_column_families(opts, 1);
	for (size_t i = 0; i < nfamilies; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_column_families(opts, path, nfamilies, names, cf_opts,
					  handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	if (value) {
		rocksdb_writeoptions_set_sync(wopts, 1);
		rocksdb_put_cf(db, wopts, handles[target_family], key,
			       key_length, (const char *)value, length, &err);
		ck_assert_ptr_null(err);
	}
	for (size_t i = 0; i < nfamilies; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_writeoptions_destroy(wopts);
	rocksdb_options_destroy(opts);
}

static void fixture_put_key(const char *path, const char *const *names,
			    size_t nfamilies, const char *key,
			    size_t key_length, const uint8_t *value,
			    size_t length)
{
	fixture_put_key_at(path, names, nfamilies, nfamilies - 1, key,
			   key_length, value, length);
}

static void fixture_put(const char *path, const char *const *names,
			size_t nfamilies, const uint8_t *value, size_t length)
{
	fixture_put_key(path, names, nfamilies, REFFS_V4_ROCKSDB_NS_KEY,
			sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, value, length);
}

static void fixture_read_key_at(const char *path, const char *const *names,
				size_t nfamilies, size_t family,
				const void *key, size_t key_length,
				const uint8_t *expected, size_t expected_length)
{
	rocksdb_column_family_handle_t *handles[8] = { 0 };
	const rocksdb_options_t *cf_opts[8];
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();
	rocksdb_t *db;
	char *err = NULL, *value;
	size_t length = 0;

	ck_assert(nfamilies <= 8 && family < nfamilies);
	rocksdb_options_set_create_if_missing(opts, 0);
	rocksdb_options_set_create_missing_column_families(opts, 0);
	for (size_t i = 0; i < nfamilies; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_for_read_only_column_families(
		opts, path, nfamilies, names, cf_opts, handles, 0, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	value = rocksdb_get_cf(db, ropts, handles[family], key, key_length,
			       &length, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(value);
	ck_assert_uint_eq(length, expected_length);
	ck_assert_mem_eq(value, expected, length);
	rocksdb_free(value);
	for (size_t i = 0; i < nfamilies; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_readoptions_destroy(ropts);
	rocksdb_options_destroy(opts);
}

static void fixture_assert_key_absent_at(const char *path,
					 const char *const *names,
					 size_t nfamilies, size_t family,
					 const void *key, size_t key_length)
{
	rocksdb_column_family_handle_t *handles[8] = { 0 };
	const rocksdb_options_t *cf_opts[8];
	rocksdb_options_t *opts = rocksdb_options_create();
	rocksdb_readoptions_t *ropts = rocksdb_readoptions_create();
	rocksdb_t *db;
	char *err = NULL, *value;
	size_t length = 0;

	ck_assert(nfamilies <= 8 && family < nfamilies);
	rocksdb_options_set_create_if_missing(opts, 0);
	rocksdb_options_set_create_missing_column_families(opts, 0);
	for (size_t i = 0; i < nfamilies; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_for_read_only_column_families(
		opts, path, nfamilies, names, cf_opts, handles, 0, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	value = rocksdb_get_cf(db, ropts, handles[family], key, key_length,
			       &length, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_null(value);
	ck_assert_uint_eq(length, 0);
	for (size_t i = 0; i < nfamilies; i++)
		rocksdb_column_family_handle_destroy(handles[i]);
	rocksdb_close(db);
	rocksdb_readoptions_destroy(ropts);
	rocksdb_options_destroy(opts);
}

static void reservation_fixture_init(char *temp, char path[PATH_MAX],
				     struct reffs_v4_rocksdb_binding *binding)
{
	struct reffs_v4_rocksdb_birth_counter counter = { 0 };
	uint8_t binding_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	char marker_path[PATH_MAX];
	static const char marker[] = REFFS_V4_ROCKSDB_DISPOSABLE_MARKER_CONTENT;
	int markerfd;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(path, PATH_MAX, "%s/namespace.rocksdb", temp);
	ck_assert(n > 0 && n < PATH_MAX);
	n = snprintf(marker_path, sizeof(marker_path), "%s/%s", temp,
		     REFFS_V4_ROCKSDB_DISPOSABLE_MARKER);
	ck_assert(n > 0 && (size_t)n < sizeof(marker_path));
	markerfd = open(marker_path,
			O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
			0600);
	ck_assert(markerfd >= 0);
	ck_assert_int_eq(write(markerfd, marker, sizeof(marker) - 1),
			 sizeof(marker) - 1);
	ck_assert_int_eq(close(markerfd), 0);
	for (unsigned int i = 0; i < 16; i++) {
		binding->store_id[i] = i + 1;
		binding->state_id[i] = i + 0x21;
		binding->root_sb_id[i] = i + 0x41;
	}
	binding->revision = binding->boot_incarnation = 1;
	binding->phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(counter.store_id, binding->store_id, 16);
	ck_assert_int_eq(
		reffs_v4_rocksdb_binding_encode(binding, binding_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put(path, family_names, 5, binding_bytes,
		    sizeof(binding_bytes));
	fixture_put_key(path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
}

static void reservation_fixture_destroy(const char *temp, const char *path)
{
	rocksdb_options_t *opts = rocksdb_options_create();
	char marker_path[PATH_MAX];
	char *err = NULL;
	int n;

	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	n = snprintf(marker_path, sizeof(marker_path), "%s/%s", temp,
		     REFFS_V4_ROCKSDB_DISPOSABLE_MARKER);
	ck_assert(n > 0 && (size_t)n < sizeof(marker_path));
	ck_assert_int_eq(unlink(marker_path), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}

START_TEST(test_current_v1_six_family_open_refuses_v4_sidecar)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-old-open-XXXXXX";
	char sbdir[PATH_MAX], path[PATH_MAX];
	rocksdb_column_family_handle_t *handles[6] = { 0 };
	const rocksdb_options_t *cf_opts[6];
	rocksdb_options_t *opts;
	rocksdb_t *db;
	char **listed;
	char *err = NULL;
	size_t count;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(sbdir, sizeof(sbdir), "%s/sb_1", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(sbdir));
	n = snprintf(path, sizeof(path), "%s/md.rocksdb", sbdir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	ck_assert_int_eq(mkdir(sbdir, 0700), 0);
	fixture_put(path, sb_family_names, 6, NULL, 0);
	opts = rocksdb_options_create();
	ck_assert_ptr_nonnull(opts);
	/* Match the current V1 backend's six named families and open options. */
	rocksdb_options_set_create_if_missing(opts, 1);
	rocksdb_options_set_create_missing_column_families(opts, 1);
	for (size_t i = 0; i < 6; i++)
		cf_opts[i] = opts;
	db = rocksdb_open_column_families(opts, path, 6, sb_family_names,
					  cf_opts, handles, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(db);
	for (size_t i = 0; i < 6; i++) {
		rocksdb_column_family_handle_destroy(handles[i]);
		handles[i] = NULL;
	}
	rocksdb_close(db);
	fixture_put(path, sb_family_names, 7, NULL, 0);
	db = rocksdb_open_column_families(opts, path, 6, sb_family_names,
					  cf_opts, handles, &err);
	ck_assert_ptr_null(db);
	ck_assert_ptr_nonnull(err);
	rocksdb_free(err);
	err = NULL;
	for (size_t i = 0; i < 6; i++)
		if (handles[i])
			rocksdb_column_family_handle_destroy(handles[i]);
	listed = rocksdb_list_column_families(opts, path, &count, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(listed);
	ck_assert_uint_eq(count, 7);
	for (size_t i = 0; i < 7; i++) {
		bool found = false;

		for (size_t j = 0; j < count; j++)
			if (!strcmp(sb_family_names[i], listed[j]))
				found = true;
		ck_assert(found);
	}
	rocksdb_list_column_families_destroy(listed, count);
	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(sbdir), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_probe_requires_existing_family_and_exact_value)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-probe-XXXXXX";
	char path[PATH_MAX];
	struct reffs_v4_rocksdb_binding binding = { 0 }, decoded = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_BINDING_LEN], out[sizeof(bytes)];
	rocksdb_options_t *opts;
	char **listed;
	char *err = NULL;
	size_t nfamilies;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, out),
			 -EIO);
	ck_assert_int_eq(access(path, F_OK), -1);
	ck_assert_int_eq(errno, ENOENT);
	fixture_put(path, family_names, 4, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	opts = rocksdb_options_create();
	listed = rocksdb_list_column_families(opts, path, &nfamilies, &err);
	ck_assert_ptr_null(err);
	ck_assert_ptr_nonnull(listed);
	ck_assert_uint_eq(nfamilies, 4);
	rocksdb_list_column_families_destroy(listed, nfamilies);
	rocksdb_options_destroy(opts);
	fixture_put(path, family_names, 5, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	for (unsigned int i = 0; i < 16; i++) {
		binding.store_id[i] = i + 1;
		binding.state_id[i] = i + 0x21;
		binding.root_sb_id[i] = i + 0x41;
	}
	binding.revision = 1;
	binding.boot_incarnation = 1;
	binding.phase = REFFS_V4_ROCKSDB_PREPARING;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&binding, bytes), 0);
	fixture_put(path, family_names, 5, bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, out),
			 0);
	ck_assert_mem_eq(out, bytes, sizeof(out));
	ck_assert_int_eq(
		reffs_v4_rocksdb_binding_decode(out, sizeof(out), &decoded), 0);
	ck_assert_mem_eq(&decoded, &binding, sizeof(binding));
	fixture_put(path, family_names, 5, bytes, sizeof(bytes) - 1);
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	fixture_put(path, family_names, 6, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_birth_index_probe_exact_existing_key)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-index-XXXXXX";
	char path[PATH_MAX];
	struct reffs_v4_rocksdb_birth_index index = { 0 }, decoded = { 0 };
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t value[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN], out[sizeof(value)];
	rocksdb_options_t *opts;
	char *err = NULL;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(path, sizeof(path), "%s/namespace.rocksdb", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	for (unsigned int i = 0; i < 16; i++) {
		index.store_id[i] = i + 1;
		index.sb_uuid[i] = i + 0x21;
		index.birth_id[i] = i + 0x41;
	}
	index.sb_id = 3;
	index.inode_no = 7;
	index.allocation_serial = 11;
	index.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(index.birth_id,
								 key),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&index, value), 0);
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, index.birth_id, out),
			 -EIO);
	ck_assert_int_eq(access(path, F_OK), -1);
	ck_assert_int_eq(errno, ENOENT);
	fixture_put(path, family_names, 5, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, index.birth_id, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	fixture_put_key(path, family_names, 5, (const char *)key, sizeof(key),
			value, sizeof(value));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, index.birth_id, out),
			 0);
	ck_assert_mem_eq(out, value, sizeof(value));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(out, sizeof(out),
							     &decoded),
			 0);
	ck_assert_mem_eq(decoded.birth_id, index.birth_id, 16);
	memset(out, 0xa5, sizeof(out));
	fixture_put_key(path, family_names, 5, (const char *)key, sizeof(key),
			value, sizeof(value) - 1);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, index.birth_id, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	fixture_put(path, family_names, 6, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, index.birth_id, out),
			 -EBADMSG);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_birth_inventory_one_snapshot)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-birth-set-XXXXXX";
	char sbdir[PATH_MAX], path[PATH_MAX];
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_birth birth[2] = { 0 };
	struct reffs_v4_rocksdb_expected_birth expected[2] = { 0 };
	uint8_t binding[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t birth_value[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t expected_sb_uuid[16];
	uint8_t wrong_sb_uuid[16];
	uint8_t inode_key[12], placeholder = 0x5a;
	rocksdb_options_t *opts;
	char *err = NULL;
	size_t checked = 99;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(sbdir, sizeof(sbdir), "%s/sb_3", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(sbdir));
	n = snprintf(path, sizeof(path), "%s/md.rocksdb", sbdir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = sb.store_id[i] = i + 1;
		ns.state_id[i] = sb.state_id[i] = i + 0x21;
		ns.root_sb_id[i] = i + 0x71;
		expected_sb_uuid[i] = sb.sb_uuid[i] = i + 0x41;
		sb.selected_root_id[i] = i + 0x61;
		expected[0].birth_id[i] = i + 0x81;
		expected[1].birth_id[i] = i + 0xa1;
	}
	ns.revision = ns.boot_incarnation = sb.revision = 1;
	sb.sb_id = 3;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	expected[0].inode_no = 7;
	expected[1].inode_no = 9;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 2, &checked),
			 -EIO);
	ck_assert_int_eq(access(sbdir, F_OK), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(mkdir(sbdir, 0700), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, binding), 0);
	fixture_put(path, sb_family_names, 7, binding, sizeof(binding));
	for (unsigned int i = 0; i < 2; i++) {
		memcpy(birth[i].store_id, ns.store_id, 16);
		memcpy(birth[i].sb_uuid, sb.sb_uuid, 16);
		memcpy(birth[i].birth_id, expected[i].birth_id, 16);
		birth[i].sb_id = 3;
		birth[i].inode_no = expected[i].inode_no;
		birth[i].revision = 1;
		birth[i].phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
		memcpy(inode_key, "ino:", 4);
		for (unsigned int j = 0; j < 8; j++)
			inode_key[4 + j] =
				(uint8_t)(expected[i].inode_no >> (56 - 8 * j));
		fixture_put_key_at(path, sb_family_names, 7, 1,
				   (const char *)inode_key, sizeof(inode_key),
				   &placeholder, sizeof(placeholder));
		ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(
					 expected[i].inode_no, birth_key),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth[i],
							       birth_value),
				 0);
		if (i == 1) {
			ck_assert_int_eq(
				reffs_v4_rocksdb_birth_inventory_probe_offline(
					temp, 3, expected_sb_uuid, &ns, &sb, 7,
					expected, 2, 2, &checked),
				-EBADMSG);
			ck_assert_uint_eq(checked, 99);
		}
		fixture_put_key(path, sb_family_names, 7,
				(const char *)birth_key, sizeof(birth_key),
				birth_value, sizeof(birth_value));
	}
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 2, &checked),
			 0);
	ck_assert_uint_eq(checked, 2);
	memcpy(wrong_sb_uuid, expected_sb_uuid, sizeof(wrong_sb_uuid));
	wrong_sb_uuid[0] ^= 1;
	checked = 99;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, wrong_sb_uuid, &ns, &sb, 7, expected,
				 2, 2, &checked),
			 -EBADMSG);
	ck_assert_uint_eq(checked, 99);
	checked = 99;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 1, &checked),
			 -E2BIG);
	ck_assert_uint_eq(checked, 99);
	birth[1].birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth[1], birth_value),
			 0);
	fixture_put_key(path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_value, sizeof(birth_value));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 2, &checked),
			 -EBADMSG);
	ck_assert_uint_eq(checked, 99);
	birth[1].birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth[1], birth_value),
			 0);
	fixture_put_key(path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_value, sizeof(birth_value));
	sb.revision = 2;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 2, &checked),
			 -EBADMSG);
	ck_assert_uint_eq(checked, 99);
	sb.revision = 1;
	memcpy(inode_key, "ino:", 4);
	memset(inode_key + 4, 0, 8);
	inode_key[11] = 10;
	fixture_put_key_at(path, sb_family_names, 7, 1, (const char *)inode_key,
			   sizeof(inode_key), &placeholder,
			   sizeof(placeholder));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 2, &checked),
			 -EBADMSG);
	ck_assert_uint_eq(checked, 99);
	fixture_put(path, sb_family_names, 8, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_inventory_probe_offline(
				 temp, 3, expected_sb_uuid, &ns, &sb, 7,
				 expected, 2, 2, &checked),
			 -EBADMSG);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(sbdir), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_birth_probe_exact_existing_key)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-birth-XXXXXX";
	char sbdir[PATH_MAX], path[PATH_MAX];
	struct reffs_v4_rocksdb_birth birth = { 0 }, decoded = { 0 };
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t value[REFFS_V4_ROCKSDB_BIRTH_LEN], out[sizeof(value)];
	rocksdb_options_t *opts;
	char *err = NULL;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(sbdir, sizeof(sbdir), "%s/sb_1", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(sbdir));
	n = snprintf(path, sizeof(path), "%s/md.rocksdb", sbdir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 0, out),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(NULL, 1, 7, out),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 7, NULL),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 7, out),
			 -EIO);
	ck_assert_int_eq(access(sbdir, F_OK), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(mkdir(sbdir, 0700), 0);
	fixture_put(path, sb_family_names, 7, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 7, out),
			 -EBADMSG);
	for (unsigned int i = 0; i < 16; i++) {
		birth.store_id[i] = i + 1;
		birth.sb_uuid[i] = i + 0x41;
		birth.birth_id[i] = i + 0x81;
	}
	birth.sb_id = 1;
	birth.inode_no = 7;
	birth.revision = 1;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(7, key), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, value), 0);
	fixture_put_key(path, sb_family_names, 7, (const char *)key,
			sizeof(key), value, sizeof(value));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 7, out),
			 0);
	ck_assert_mem_eq(out, value, sizeof(value));
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_decode(out, sizeof(out), &decoded), 0);
	ck_assert_mem_eq(&decoded, &birth, sizeof(birth));
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 8, out),
			 -EBADMSG);
	for (unsigned int i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	fixture_put_key(path, sb_family_names, 7, (const char *)key,
			sizeof(key), value, sizeof(value) - 1);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 7, out),
			 -EBADMSG);
	for (unsigned int i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	fixture_put(path, sb_family_names, 8, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(temp, 1, 7, out),
			 -EBADMSG);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(sbdir), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_birth_index_and_sidecar_join_two_databases)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-index-join-XXXXXX";
	char ns_path[PATH_MAX], sbdir[PATH_MAX], sb_path[PATH_MAX];
	struct reffs_v4_rocksdb_binding ns = { 0 }, read_ns = { 0 };
	struct reffs_v4_rocksdb_sb_binding sb = { 0 }, read_sb = { 0 };
	struct reffs_v4_rocksdb_birth_index index = { 0 }, read_index = { 0 };
	struct reffs_v4_rocksdb_birth_index inventory[2];
	struct reffs_v4_rocksdb_birth birth = { 0 }, read_birth = { 0 };
	uint8_t ns_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t index_key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t got_ns[sizeof(ns_bytes)], got_sb[sizeof(sb_bytes)];
	uint8_t got_index[sizeof(index_bytes)], got_birth[sizeof(birth_bytes)];
	rocksdb_options_t *opts;
	char *err = NULL;
	size_t inventory_count = 99;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(ns_path, sizeof(ns_path), "%s/namespace.rocksdb", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(ns_path));
	n = snprintf(sbdir, sizeof(sbdir), "%s/sb_3", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(sbdir));
	n = snprintf(sb_path, sizeof(sb_path), "%s/md.rocksdb", sbdir);
	ck_assert(n > 0 && (size_t)n < sizeof(sb_path));
	ck_assert_int_eq(mkdir(sbdir, 0700), 0);
	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = sb.store_id[i] = i + 1;
		ns.state_id[i] = sb.state_id[i] = i + 0x21;
		ns.root_sb_id[i] = i + 0x41;
		sb.sb_uuid[i] = i + 0x61;
		sb.selected_root_id[i] = i + 0x81;
		index.birth_id[i] = i + 0xa1;
	}
	ns.revision = ns.boot_incarnation = sb.revision = 1;
	ns.phase = REFFS_V4_ROCKSDB_ENABLED;
	sb.sb_id = index.sb_id = birth.sb_id = 3;
	index.inode_no = birth.inode_no = 7;
	index.allocation_serial = 11;
	index.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	birth.revision = 1;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	memcpy(index.store_id, ns.store_id, 16);
	memcpy(index.sb_uuid, sb.sb_uuid, 16);
	memcpy(birth.store_id, ns.store_id, 16);
	memcpy(birth.sb_uuid, sb.sb_uuid, 16);
	memcpy(birth.birth_id, index.birth_id, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&ns, ns_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, sb_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(index.birth_id,
								 index_key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(7, birth_key), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, birth_bytes), 0);
	fixture_put(ns_path, family_names, 5, ns_bytes, sizeof(ns_bytes));
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	fixture_put(sb_path, sb_family_names, 7, sb_bytes, sizeof(sb_bytes));
	fixture_put_key(sb_path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_bytes, sizeof(birth_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_namespace_probe_offline(temp, got_ns),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 3, got_sb), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, index.birth_id, got_index),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_probe_offline(temp, 3, 7, got_birth), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(got_ns, sizeof(got_ns),
							 &read_ns),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(
				 got_sb, sizeof(got_sb), &read_sb),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
				 got_index, sizeof(got_index), &read_index),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_decode(
				 got_birth, sizeof(got_birth), &read_birth),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_identity_join(
				 &read_ns, &read_sb, 3, sb.sb_uuid, index_key,
				 sizeof(index_key), &read_index, &read_birth),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_inventory_probe_offline(
				 temp, &read_ns, 2, inventory,
				 &inventory_count),
			 0);
	ck_assert_uint_eq(inventory_count, 1);
	ck_assert_mem_eq(inventory[0].birth_id, birth.birth_id, 16);
	index.birth_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 temp, birth.birth_id, got_index),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
				 got_index, sizeof(got_index), &read_index),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_identity_join(
				 &read_ns, &read_sb, 3, sb.sb_uuid, index_key,
				 sizeof(index_key), &read_index, &read_birth),
			 -EBADMSG);
	memset(inventory, 0xa5, sizeof(inventory));
	inventory_count = 99;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_inventory_probe_offline(
				 temp, &read_ns, 2, inventory,
				 &inventory_count),
			 -EBADMSG);
	ck_assert_uint_eq(inventory_count, 99);
	for (size_t i = 0; i < sizeof(inventory); i++)
		ck_assert_uint_eq(((uint8_t *)inventory)[i], 0xa5);
	index.birth_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	index.birth_id[0] ^= 2;
	index.allocation_serial++;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(index.birth_id,
								 index_key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_inventory_probe_offline(
				 temp, &read_ns, 1, inventory,
				 &inventory_count),
			 -E2BIG);
	ck_assert_uint_eq(inventory_count, 99);
	for (size_t i = 0; i < sizeof(inventory); i++)
		ck_assert_uint_eq(((uint8_t *)inventory)[i], 0xa5);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_inventory_probe_offline(
				 temp, &read_ns, 2, inventory,
				 &inventory_count),
			 0);
	ck_assert_uint_eq(inventory_count, 2);
	index.allocation_serial--;
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	memset(inventory, 0xa5, sizeof(inventory));
	inventory_count = 99;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_inventory_probe_offline(
				 temp, &read_ns, 2, inventory,
				 &inventory_count),
			 -EBADMSG);
	ck_assert_uint_eq(inventory_count, 99);
	for (size_t i = 0; i < sizeof(inventory); i++)
		ck_assert_uint_eq(((uint8_t *)inventory)[i], 0xa5);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, sb_path, &err);
	ck_assert_ptr_null(err);
	rocksdb_destroy_db(opts, ns_path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(sbdir), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_birth_counter_inventory_one_snapshot)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-counter-scan-XXXXXX";
	char ns_path[PATH_MAX];
	struct reffs_v4_rocksdb_binding ns = { 0 };
	struct reffs_v4_rocksdb_birth_counter counter = { 0 };
	struct reffs_v4_rocksdb_birth_counter result, sentinel;
	struct reffs_v4_rocksdb_birth_index index = { 0 }, inventory[3];
	uint8_t ns_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t index_key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	rocksdb_options_t *opts;
	char *err = NULL;
	size_t count = 99;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(ns_path, sizeof(ns_path), "%s/namespace.rocksdb", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(ns_path));
	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = i + 1;
		ns.state_id[i] = i + 0x21;
		ns.root_sb_id[i] = i + 0x41;
		index.sb_uuid[i] = i + 0x61;
		index.birth_id[i] = i + 0x81;
	}
	ns.revision = ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	memcpy(counter.store_id, ns.store_id, 16);
	memcpy(index.store_id, ns.store_id, 16);
	index.sb_id = 3;
	index.inode_no = 7;
	index.allocation_serial = 11;
	index.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&ns, ns_bytes), 0);
	fixture_put(ns_path, family_names, 5, ns_bytes, sizeof(ns_bytes));
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	memset(inventory, 0xa5, sizeof(inventory));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_uint_eq(count, 99);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes) - 1);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_uint_eq(count, 99);
	fixture_put_key(ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(result.high_water, 0);
	counter.high_water = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(result.high_water, UINT64_MAX);
	counter.high_water = 11;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(result.high_water, 11);
	ck_assert_mem_eq(result.store_id, ns.store_id, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(index.birth_id,
								 index_key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_mem_eq(inventory[0].birth_id, index.birth_id, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count),
			 -EBADMSG);
	counter.high_water = 10;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	memset(inventory, 0xa5, sizeof(inventory));
	count = 99;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_uint_eq(count, 99);
	for (size_t i = 0; i < sizeof(inventory); i++)
		ck_assert_uint_eq(((uint8_t *)inventory)[i], 0xa5);
	counter.high_water = 12;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	index.birth_id[0]++;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(index.birth_id,
								 index_key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_uint_eq(count, 99);
	index.allocation_serial = 12;
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&index, index_bytes), 0);
	fixture_put_key(ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 1, inventory, &count, &result),
			 -E2BIG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_uint_eq(count, 99);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 0);
	ck_assert_uint_eq(count, 2);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	memset(inventory, 0xa5, sizeof(inventory));
	count = 99;
	inject_iter_error = true;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 2, inventory, &count, &result),
			 -EIO);
	inject_iter_error = false;
	ck_assert_uint_eq(injected_iter_errors, 1);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_uint_eq(count, 99);
	for (size_t i = 0; i < sizeof(inventory); i++)
		ck_assert_uint_eq(((uint8_t *)inventory)[i], 0xa5);
	fixture_put_key(ns_path, family_names, 5, "zz-extra", 8, counter_bytes,
			sizeof(counter_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &ns, 3, inventory, &count, &result),
			 -EBADMSG);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, ns_path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_sb_probe_requires_exact_existing_family_set)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-sb-probe-XXXXXX";
	char sbdir[PATH_MAX], path[PATH_MAX];
	struct reffs_v4_rocksdb_sb_binding binding = { 0 }, decoded = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN], out[sizeof(bytes)];
	rocksdb_options_t *opts;
	char *err = NULL;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(sbdir, sizeof(sbdir), "%s/sb_1", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(sbdir));
	n = snprintf(path, sizeof(path), "%s/md.rocksdb", sbdir);
	ck_assert(n > 0 && (size_t)n < sizeof(path));
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, out), -EIO);
	ck_assert_int_eq(access(sbdir, F_OK), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(mkdir(sbdir, 0700), 0);
	fixture_put(path, sb_family_names, 6, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, out),
			 -EBADMSG);
	fixture_put(path, sb_family_names, 7, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, out),
			 -EBADMSG);
	for (unsigned int i = 0; i < 16; i++) {
		binding.store_id[i] = i + 1;
		binding.state_id[i] = i + 0x21;
		binding.sb_uuid[i] = i + 0x41;
		binding.selected_root_id[i] = i + 0x61;
	}
	binding.sb_id = 1;
	binding.revision = 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&binding, bytes),
			 0);
	fixture_put(path, sb_family_names, 7, bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, out), 0);
	ck_assert_mem_eq(out, bytes, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_decode(out, sizeof(out),
							    &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &binding, sizeof(binding));
	fixture_put(path, sb_family_names, 7, bytes, sizeof(bytes) - 1);
	memset(out, 0xa5, sizeof(out));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, out),
			 -EBADMSG);
	fixture_put(path, sb_family_names, 8, NULL, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, out),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0xa5);
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(sbdir), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_offline_probe_snapshot_rejects_cross_db_identity_mismatch)
{
	char temp[] = "/tmp/reffs-v4-rocksdb-join-XXXXXX";
	char ns_path[PATH_MAX], sbdir[PATH_MAX], sb_path[PATH_MAX];
	struct reffs_v4_rocksdb_binding ns = { 0 }, result, sentinel;
	struct reffs_v4_rocksdb_sb_binding sb = { 0 };
	struct reffs_v4_rocksdb_expected_sb expected = { .sb_id = 1 };
	struct reffs_v4_rocksdb_record_slice slice;
	uint8_t ns_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t read_ns[sizeof(ns_bytes)], read_sb[sizeof(sb_bytes)];
	rocksdb_options_t *opts;
	char *err = NULL;
	int n;

	ck_assert_ptr_nonnull(mkdtemp(temp));
	n = snprintf(ns_path, sizeof(ns_path), "%s/namespace.rocksdb", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(ns_path));
	n = snprintf(sbdir, sizeof(sbdir), "%s/sb_1", temp);
	ck_assert(n > 0 && (size_t)n < sizeof(sbdir));
	n = snprintf(sb_path, sizeof(sb_path), "%s/md.rocksdb", sbdir);
	ck_assert(n > 0 && (size_t)n < sizeof(sb_path));
	ck_assert_int_eq(mkdir(sbdir, 0700), 0);
	for (unsigned int i = 0; i < 16; i++) {
		ns.store_id[i] = sb.store_id[i] = i + 1;
		ns.state_id[i] = sb.state_id[i] = i + 0x21;
		ns.root_sb_id[i] = sb.sb_uuid[i] = i + 0x41;
		sb.selected_root_id[i] = i + 0x61;
	}
	ns.revision = sb.revision = 1;
	ns.boot_incarnation = 1;
	ns.phase = REFFS_V4_ROCKSDB_PREPARING;
	sb.sb_id = 1;
	expected.sb_id = 1;
	memcpy(expected.sb_uuid, sb.sb_uuid, 16);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_encode(&ns, ns_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, sb_bytes), 0);
	fixture_put(ns_path, family_names, 5, ns_bytes, sizeof(ns_bytes));
	fixture_put(sb_path, sb_family_names, 7, sb_bytes, sizeof(sb_bytes));
	ck_assert_int_eq(
		reffs_v4_rocksdb_namespace_probe_offline(temp, read_ns), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, read_sb),
			 0);
	slice = (struct reffs_v4_rocksdb_record_slice){
		.bytes = read_sb,
		.length = sizeof(read_sb),
	};
	memset(&result, 0xa5, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 read_ns, sizeof(read_ns), &slice, 1, &expected,
				 1, &result),
			 0);
	ck_assert_mem_eq(&result, &ns, sizeof(ns));
	sb.state_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&sb, sb_bytes), 0);
	fixture_put(sb_path, sb_family_names, 7, sb_bytes, sizeof(sb_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_sb_probe_offline(temp, 1, read_sb),
			 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_snapshot_validate(
				 read_ns, sizeof(read_ns), &slice, 1, &expected,
				 1, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	opts = rocksdb_options_create();
	rocksdb_destroy_db(opts, sb_path, &err);
	ck_assert_ptr_null(err);
	rocksdb_destroy_db(opts, ns_path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(sbdir), 0);
	ck_assert_int_eq(rmdir(temp), 0);
}
END_TEST

START_TEST(test_disposable_reservation_owner_and_exact_retry)
{
	char temp[] = "/tmp/reffs-v4-reservation-owner-XXXXXX";
	char path[PATH_MAX], marker[PATH_MAX], parked_marker[PATH_MAX];
	struct reffs_v4_rocksdb_binding binding = { 0 };
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	struct reffs_v4_rocksdb_reservation_owner *owner = NULL, *other = NULL;
	struct reffs_v4_rocksdb_birth_index result, inventory[2];
	struct reffs_v4_rocksdb_birth_counter counter;
	size_t count = 99;

	reservation_fixture_init(temp, path, &binding);
	memcpy(request.store_id, binding.store_id, 16);
	for (unsigned int i = 0; i < 16; i++) {
		request.sb_uuid[i] = i + 0x61;
		request.birth_id[i] = i + 0x81;
	}
	request.sb_id = 3;
	request.inode_no = 7;
	ck_assert(snprintf(marker, sizeof(marker), "%s/%s", temp,
			   REFFS_V4_ROCKSDB_DISPOSABLE_MARKER) > 0);
	ck_assert(snprintf(parked_marker, sizeof(parked_marker),
			   "%s/parked-marker", temp) > 0);
	ck_assert_int_eq(rename(marker, parked_marker), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 -ENOENT);
	ck_assert_ptr_null(owner);
	ck_assert_int_eq(rename(parked_marker, marker), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 0);
	ck_assert_ptr_nonnull(owner);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &other),
			 -EBUSY);
	ck_assert_ptr_null(other);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 0);
	ck_assert_uint_eq(result.allocation_serial, 1);
	ck_assert_uint_eq(result.phase, REFFS_V4_ROCKSDB_BIRTH_RESERVED);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 0);
	ck_assert_uint_eq(result.allocation_serial, 1);
	request.inode_no++;
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 -EEXIST);
	request.inode_no--;
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 2, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(counter.high_water, 1);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 0);
	request.birth_id[0]++;
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 0);
	ck_assert_uint_eq(result.allocation_serial, 2);
	request.birth_id[0]++;
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 -E2BIG);
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 2, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(counter.high_water, 2);
	reservation_fixture_destroy(temp, path);
}
END_TEST

START_TEST(test_disposable_reservation_gap_remains_consumed)
{
	char temp[] = "/tmp/reffs-v4-reservation-gap-XXXXXX";
	char path[PATH_MAX];
	struct reffs_v4_rocksdb_binding binding = { 0 };
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	struct reffs_v4_rocksdb_reservation_owner *owner = NULL;
	struct reffs_v4_rocksdb_birth_counter counter = { 0 };
	struct reffs_v4_rocksdb_birth_index result, inventory[1];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	size_t count = 99;

	reservation_fixture_init(temp, path, &binding);
	memcpy(counter.store_id, binding.store_id, 16);
	counter.high_water = 7;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	memcpy(request.store_id, binding.store_id, 16);
	for (unsigned int i = 0; i < 16; i++) {
		request.sb_uuid[i] = i + 0x61;
		request.birth_id[i] = i + 0x81;
	}
	request.sb_id = 3;
	request.inode_no = 7;
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 1, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 0);
	ck_assert_uint_eq(result.allocation_serial, 8);
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 1, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(counter.high_water, 8);
	ck_assert_uint_eq(inventory[0].allocation_serial, 8);
	reservation_fixture_destroy(temp, path);
}
END_TEST

START_TEST(test_disposable_reservation_failure_poison_and_recovery)
{
	char temp[] = "/tmp/reffs-v4-reservation-failure-XXXXXX";
	char path[PATH_MAX];
	struct reffs_v4_rocksdb_binding binding = { 0 };
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	struct reffs_v4_rocksdb_reservation_owner *owner = NULL;
	struct reffs_v4_rocksdb_birth_index result, sentinel, inventory[2];
	struct reffs_v4_rocksdb_birth_counter counter;
	size_t count = 99;

	reservation_fixture_init(temp, path, &binding);
	memcpy(request.store_id, binding.store_id, 16);
	for (unsigned int i = 0; i < 16; i++) {
		request.sb_uuid[i] = i + 0x61;
		request.birth_id[i] = i + 0x81;
	}
	request.sb_id = 3;
	request.inode_no = 7;
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_FAIL_BEFORE_WRITE,
				 &result),
			 -EIO);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 -EIO);
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 2, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(counter.high_water, 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_FAIL_AFTER_WRITE,
				 &result),
			 -EIO);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 2, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(counter.high_water, 1);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 0);
	ck_assert_uint_eq(result.allocation_serial, 1);
	request.birth_id[0]++;
	memset(&result, 0xa5, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_FAIL_READBACK,
				 &result),
			 -EIO);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 2, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(counter.high_water, 2);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 0);
	ck_assert_uint_eq(result.allocation_serial, 2);
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	owner = NULL;
	counter.store_id[0] ^= 1;
	{
		uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];

		ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
								       bytes),
				 0);
		fixture_put_key(path, family_names, 5,
				REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
				sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
				bytes, sizeof(bytes));
	}
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 2, &owner),
			 -EBADMSG);
	ck_assert_ptr_null(owner);
	reservation_fixture_destroy(temp, path);
}
END_TEST

START_TEST(test_disposable_reservation_exhausted_counter_refuses_write)
{
	char temp[] = "/tmp/reffs-v4-reservation-exhausted-XXXXXX";
	char path[PATH_MAX];
	struct reffs_v4_rocksdb_binding binding = { 0 };
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	struct reffs_v4_rocksdb_reservation_owner *owner = NULL;
	struct reffs_v4_rocksdb_birth_counter counter = { 0 };
	struct reffs_v4_rocksdb_birth_index result, sentinel, inventory[1];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	size_t count = 99;

	reservation_fixture_init(temp, path, &binding);
	memcpy(counter.store_id, binding.store_id, 16);
	counter.high_water = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	memcpy(request.store_id, binding.store_id, 16);
	for (unsigned int i = 0; i < 16; i++) {
		request.sb_uuid[i] = i + 0x61;
		request.birth_id[i] = i + 0x81;
	}
	request.sb_id = 3;
	request.inode_no = 7;
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 temp, &binding, 1, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &result),
			 -EOVERFLOW);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 temp, &binding, 1, inventory, &count,
				 &counter),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(counter.high_water, UINT64_MAX);
	reservation_fixture_destroy(temp, path);
}
END_TEST

struct prepare_fixture {
	char temp[64];
	char ns_path[PATH_MAX];
	char sb_dir[PATH_MAX];
	char sb_path[PATH_MAX];
	struct reffs_v4_rocksdb_binding ns;
	struct reffs_v4_rocksdb_sb_binding sb;
	struct reffs_v4_rocksdb_birth_index parent;
	struct reffs_v4_rocksdb_birth_index child;
	struct reffs_v4_inode_record inode;
	struct reffs_v4_rocksdb_edge edge;
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN];
	struct reffs_v4_rocksdb_reservation_owner *owner;
};

static void prepare_fixture_init(struct prepare_fixture *f)
{
	struct reffs_v4_rocksdb_birth_counter counter = { 0 };
	struct reffs_v4_rocksdb_birth parent_birth = { 0 };
	struct reffs_v4_rocksdb_root_inode root = { 0 };
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t parent_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	int n;

	strcpy(f->temp, "/tmp/reffs-v4-prepare-XXXXXX");
	reservation_fixture_init(f->temp, f->ns_path, &f->ns);
	n = snprintf(f->sb_dir, sizeof(f->sb_dir), "%s/sb_1", f->temp);
	ck_assert(n > 0 && (size_t)n < sizeof(f->sb_dir));
	n = snprintf(f->sb_path, sizeof(f->sb_path), "%s/md.rocksdb",
		     f->sb_dir);
	ck_assert(n > 0 && (size_t)n < sizeof(f->sb_path));
	ck_assert_int_eq(mkdir(f->sb_dir, 0700), 0);
	memcpy(f->sb.store_id, f->ns.store_id, 16);
	memcpy(f->sb.state_id, f->ns.state_id, 16);
	memcpy(f->sb.sb_uuid, f->ns.root_sb_id, 16);
	for (unsigned int i = 0; i < 16; i++) {
		f->sb.selected_root_id[i] = i + 0x81;
		f->parent.birth_id[i] = i + 0x81;
		f->child.birth_id[i] = i + 0xa1;
	}
	f->sb.sb_id = f->sb.revision = 1;
	ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(&f->sb, sb_bytes),
			 0);
	fixture_put_key(f->sb_path, sb_family_names, 7, REFFS_V4_ROCKSDB_SB_KEY,
			sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			sizeof(sb_bytes));
	memcpy(f->parent.store_id, f->ns.store_id, 16);
	memcpy(f->parent.sb_uuid, f->sb.sb_uuid, 16);
	f->parent.sb_id = 1;
	f->parent.inode_no = 7;
	f->parent.allocation_serial = 1;
	f->parent.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(
				 f->parent.birth_id, key),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&f->parent,
							     index_bytes),
			 0);
	fixture_put_key(f->ns_path, family_names, 5, (const char *)key,
			sizeof(key), index_bytes, sizeof(index_bytes));
	memcpy(counter.store_id, f->ns.store_id, 16);
	counter.high_water = 1;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(f->ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	memcpy(parent_birth.store_id, f->parent.store_id, 16);
	memcpy(parent_birth.sb_uuid, f->parent.sb_uuid, 16);
	memcpy(parent_birth.birth_id, f->parent.birth_id, 16);
	parent_birth.sb_id = 1;
	parent_birth.inode_no = 7;
	parent_birth.revision = 1;
	parent_birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(7, parent_key), 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_encode(&parent_birth, birth_bytes), 0);
	memcpy(root.store_id, f->parent.store_id, 16);
	memcpy(root.sb_uuid, f->parent.sb_uuid, 16);
	memcpy(root.birth_id, f->parent.birth_id, 16);
	root.inode_no = f->parent.inode_no;
	root.revision = parent_birth.revision;
	root.mode = S_IFDIR | 0750;
	root.nlink = 2;
	root.phase = REFFS_V4_ROCKSDB_ROOT_ENABLED;
	ck_assert_int_eq(
		reffs_v4_rocksdb_root_inode_encode(&root, f->root_bytes), 0);
	fixture_put_key(f->sb_path, sb_family_names, 7,
			(const char *)parent_key, sizeof(parent_key),
			birth_bytes, sizeof(birth_bytes));
	inode_key[11] = 7;
	fixture_put_key_at(f->sb_path, sb_family_names, 7, 1,
			   (const char *)inode_key, sizeof(inode_key),
			   f->root_bytes, sizeof(f->root_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f->temp, &f->ns, 2, &f->owner),
			 0);
	memcpy(request.store_id, f->ns.store_id, 16);
	memcpy(request.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(request.birth_id, f->child.birth_id, 16);
	request.sb_id = 1;
	request.inode_no = 9;
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 f->owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT, &f->child),
			 0);
	memcpy(f->inode.store_id, f->ns.store_id, 16);
	memcpy(f->inode.super_id, f->sb.sb_uuid, 16);
	memcpy(f->inode.file_id, f->child.birth_id, 16);
	f->inode.inode_no = 9;
	f->inode.revision = 1;
	f->inode.phase = REFFS_V4_INODE_PREPARING;
	f->inode.metadata.nlink = 1;
	f->inode.metadata.mode = S_IFREG | 0600;
	f->inode.metadata.parent_ino = 7;
	memcpy(f->edge.store_id, f->ns.store_id, 16);
	memcpy(f->edge.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(f->edge.parent_birth_id, f->parent.birth_id, 16);
	memcpy(f->edge.child_birth_id, f->child.birth_id, 16);
	f->edge.parent_inode_no = 7;
	f->edge.child_inode_no = 9;
	f->edge.cookie = 4;
	f->edge.phase = REFFS_V4_ROCKSDB_EDGE_PREPARING;
	f->edge.name_len = 5;
	memcpy(f->edge.name, "child", 5);
}

static void prepare_fixture_destroy(struct prepare_fixture *f)
{
	rocksdb_options_t *opts = rocksdb_options_create();
	char *err = NULL;

	reffs_v4_rocksdb_reservation_owner_close_disposable(f->owner);
	rocksdb_destroy_db(opts, f->sb_path, &err);
	ck_assert_ptr_null(err);
	rocksdb_options_destroy(opts);
	ck_assert_int_eq(rmdir(f->sb_dir), 0);
	reservation_fixture_destroy(f->temp, f->ns_path);
}

START_TEST(test_disposable_prepare_child_cold_join)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth result = { 0 };
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	struct reffs_v4_rocksdb_birth_index observed_index = { 0 };
	size_t inode_len = 0, edge_len = 0;

	prepare_fixture_init(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &result),
			 0);
	ck_assert_uint_eq(result.phase, REFFS_V4_ROCKSDB_BIRTH_PREPARING);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 f.temp, f.child.birth_id, index_bytes),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
				 index_bytes, sizeof(index_bytes),
				 &observed_index),
			 0);
	ck_assert_uint_eq(observed_index.phase,
			  REFFS_V4_ROCKSDB_BIRTH_RESERVED);
	ck_assert_int_eq(reffs_v4_inode_encode(&f.inode, inode_bytes,
					       sizeof(inode_bytes), &inode_len),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&f.edge, edge_bytes,
						      sizeof(edge_bytes),
						      &edge_len),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_edge_key_encode(f.edge.parent_birth_id,
						 f.edge.cookie, edge_key),
		0);
	inode_key[11] = 9;
	fixture_read_key_at(f.sb_path, sb_family_names, 7, 1, inode_key,
			    sizeof(inode_key), inode_bytes, inode_len);
	fixture_read_key_at(f.sb_path, sb_family_names, 7, 6, edge_key,
			    sizeof(edge_key), edge_bytes, edge_len);
	ck_assert_mem_eq(result.birth_id, f.child.birth_id, 16);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9, bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_decode(bytes, sizeof(bytes),
						       &result),
			 0);
	ck_assert_uint_eq(result.phase, REFFS_V4_ROCKSDB_BIRTH_PREPARING);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_prepare_child_failure_is_uncertain)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth result, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];

	prepare_fixture_init(&f);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(
		reffs_v4_rocksdb_prepare_child_disposable(
			f.owner, &f.sb, &f.parent, &f.child, &f.inode, &f.edge,
			REFFS_V4_ROCKSDB_PREPARE_FAIL_BEFORE_WRITE, &result),
		-EIO);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9,
							      bytes),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &result),
			 -EIO);
	prepare_fixture_destroy(&f);
	memset(&f, 0, sizeof(f));
	prepare_fixture_init(&f);
	ck_assert_int_eq(
		reffs_v4_rocksdb_prepare_child_disposable(
			f.owner, &f.sb, &f.parent, &f.child, &f.inode, &f.edge,
			REFFS_V4_ROCKSDB_PREPARE_FAIL_AFTER_WRITE, &result),
		-EIO);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9, bytes), 0);
	prepare_fixture_destroy(&f);
	memset(&f, 0, sizeof(f));
	prepare_fixture_init(&f);
	ck_assert_int_eq(
		reffs_v4_rocksdb_prepare_child_disposable(
			f.owner, &f.sb, &f.parent, &f.child, &f.inode, &f.edge,
			REFFS_V4_ROCKSDB_PREPARE_FAIL_READBACK, &result),
		-EIO);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9, bytes), 0);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_prepare_child_refuses_overwrite)
{
	static const uint8_t preexisting[] = { 0x51, 0x52 };

	for (unsigned int target = 0; target < 4; target++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_birth result, sentinel;
		uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
		uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
		uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
		const void *key;
		size_t key_length, family;

		prepare_fixture_init(&f);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 f.edge.parent_birth_id, f.edge.cookie,
					 edge_key),
				 0);
		if (target == 3)
			edge_key[30] =
				5; /* Another cookie, same selected root. */
		ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(
					 f.child.inode_no, birth_key),
				 0);
		inode_key[11] = 9;
		key = target == 0 ? inode_key :
		      target == 1 ? birth_key :
				    edge_key;
		key_length = target == 0 ? sizeof(inode_key) :
			     target == 1 ? sizeof(birth_key) :
					   sizeof(edge_key);
		family = target == 0 ? 1 : 6;
		fixture_put_key_at(f.sb_path, sb_family_names, 7, family, key,
				   key_length, preexisting,
				   sizeof(preexisting));
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		memset(&result, 0xa5, sizeof(result));
		sentinel = result;
		ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
					 f.owner, &f.sb, &f.parent, &f.child,
					 &f.inode, &f.edge,
					 REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
					 &result),
				 -EEXIST);
		ck_assert_mem_eq(&result, &sentinel, sizeof(result));
		fixture_read_key_at(f.sb_path, sb_family_names, 7, family, key,
				    key_length, preexisting,
				    sizeof(preexisting));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_prepare_child_requires_retained_parent)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth result, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];

	prepare_fixture_init(&f);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	f.parent.allocation_serial++;
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9,
							      bytes),
			 -EBADMSG);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_prepare_child_requires_sb_owner)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth result, sentinel;
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	int competing_fd;

	prepare_fixture_init(&f);
	competing_fd = open(f.sb_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert(competing_fd >= 0);
	ck_assert_int_eq(flock(competing_fd, LOCK_EX | LOCK_NB), 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &result),
			 -EBUSY);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9,
							      bytes),
			 -EBADMSG);
	ck_assert_int_eq(close(competing_fd), 0);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_prepare_child_rejects_wrong_root_birth)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_root_inode wrong_root = { 0 };
	struct reffs_v4_rocksdb_birth result, sentinel;
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];

	prepare_fixture_init(&f);
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_decode(
				 f.root_bytes, sizeof(f.root_bytes),
				 &wrong_root),
			 0);
	wrong_root.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_encode(&wrong_root,
							    f.root_bytes),
			 0);
	inode_key[11] = 7;
	fixture_put_key_at(f.sb_path, sb_family_names, 7, 1,
			   (const char *)inode_key, sizeof(inode_key),
			   f.root_bytes, sizeof(f.root_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_probe_offline(f.temp, 1, 9,
							      bytes),
			 -EBADMSG);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_one_child_exact_inventory)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth prepared = { 0 };
	struct reffs_v4_inode_record result = { 0 };

	prepare_fixture_init(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &prepared),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_one_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.edge,
				 f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_CHILD_PREPARED, &result),
			 0);
	ck_assert_mem_eq(&result, &f.inode, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_one_child_inventory_refuses_bad_set)
{
	static const uint8_t bad_value[] = { 0x51 };

	for (unsigned int mode = 0; mode < 8; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_birth prepared = { 0 };
		struct reffs_v4_inode_record result, sentinel;
		struct reffs_v4_rocksdb_edge altered;
		struct reffs_v4_rocksdb_sb_binding altered_sb;
		uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
		uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
		uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
		uint8_t altered_edge[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
		uint8_t altered_sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
		size_t altered_edge_len = 0;

		prepare_fixture_init(&f);
		ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
					 f.owner, &f.sb, &f.parent, &f.child,
					 &f.inode, &f.edge,
					 REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
					 &prepared),
				 0);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 f.edge.parent_birth_id, f.edge.cookie,
					 edge_key),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(
					 f.child.inode_no, birth_key),
				 0);
		if (mode == 0)
			fixture_put_key(f.sb_path, sb_family_names, 7,
					"unexpected", 10, bad_value,
					sizeof(bad_value));
		else if (mode == 1)
			fixture_delete_key_at(f.sb_path, sb_family_names, 7, 6,
					      edge_key, sizeof(edge_key));
		else if (mode == 2)
			fixture_put_key(f.sb_path, sb_family_names, 7,
					(const char *)birth_key,
					sizeof(birth_key), bad_value,
					sizeof(bad_value));
		else if (mode == 3) {
			inode_key[11] = 11;
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 1,
					   (const char *)inode_key,
					   sizeof(inode_key), bad_value,
					   sizeof(bad_value));
		} else if (mode == 4)
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 2,
					   "unexpected", 10, bad_value,
					   sizeof(bad_value));
		else if (mode == 5) {
			altered = f.edge;
			altered.name[0] = 'C';
			ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(
						 &altered, altered_edge,
						 sizeof(altered_edge),
						 &altered_edge_len),
					 0);
			fixture_put_key(f.sb_path, sb_family_names, 7,
					(const char *)edge_key,
					sizeof(edge_key), altered_edge,
					altered_edge_len);
		} else if (mode == 6) {
			inode_key[11] = 7;
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 1,
					   (const char *)inode_key,
					   sizeof(inode_key), bad_value,
					   sizeof(bad_value));
		} else {
			altered_sb = f.sb;
			altered_sb.state_id[0] ^= 1;
			ck_assert_int_eq(reffs_v4_rocksdb_sb_binding_encode(
						 &altered_sb, altered_sb_bytes),
					 0);
			fixture_put_key(f.sb_path, sb_family_names, 7,
					REFFS_V4_ROCKSDB_SB_KEY,
					sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1,
					altered_sb_bytes,
					sizeof(altered_sb_bytes));
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		memset(&result, 0xa5, sizeof(result));
		sentinel = result;
		ck_assert_int_eq(
			reffs_v4_rocksdb_one_child_inventory_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &f.edge,
				f.root_bytes, sizeof(f.root_bytes),
				REFFS_V4_ROCKSDB_CHILD_PREPARED, &result),
			-EBADMSG);
		ck_assert_mem_eq(&result, &sentinel, sizeof(result));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_one_child_inventory_iterator_error_dominates)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth prepared = { 0 };
	struct reffs_v4_inode_record result, sentinel;

	prepare_fixture_init(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, REFFS_V4_ROCKSDB_PREPARE_NO_FAULT,
				 &prepared),
			 0);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	iter_error_calls = 0;
	inject_iter_error_skip =
		1; /* Namespace scan; fail a per-SB iterator. */
	injected_iter_errors = 0;
	inject_iter_error = true;
	ck_assert_int_eq(reffs_v4_rocksdb_one_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.edge,
				 f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_CHILD_PREPARED, &result),
			 -EIO);
	inject_iter_error = false;
	inject_iter_error_skip = 0;
	ck_assert_uint_eq(injected_iter_errors, 1);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

static void prepare_fixture_write_child(struct prepare_fixture *f);

START_TEST(test_disposable_child_classifier_iterator_error_dominates)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_inode_record result, sentinel;
	enum reffs_v4_rocksdb_child_inventory_state state = 99;

	prepare_fixture_init(&f);
	prepare_fixture_write_child(&f);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	iter_error_calls = 0;
	inject_iter_error_skip = 2; /* Two namespace scans, then per-SB. */
	injected_iter_errors = 0;
	inject_iter_error = true;
	ck_assert_int_eq(reffs_v4_rocksdb_classify_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.edge,
				 f.root_bytes, sizeof(f.root_bytes), &state,
				 &result),
			 -EIO);
	inject_iter_error = false;
	inject_iter_error_skip = 0;
	ck_assert_uint_eq(injected_iter_errors, 1);
	ck_assert_int_eq(state, 99);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

static void prepare_fixture_write_child(struct prepare_fixture *f)
{
	struct reffs_v4_rocksdb_birth prepared = { 0 };

	ck_assert_int_eq(reffs_v4_rocksdb_prepare_child_disposable(
				 f->owner, &f->sb, &f->parent, &f->child,
				 &f->inode, &f->edge,
				 REFFS_V4_ROCKSDB_PREPARE_NO_FAULT, &prepared),
			 0);
}

START_TEST(test_disposable_publish_child_ordered_success)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth_index published = { 0 };
	struct reffs_v4_rocksdb_birth_index records[2];
	struct reffs_v4_rocksdb_birth_counter before_counter, after_counter;
	struct reffs_v4_inode_record cold = { 0 };
	struct reffs_v4_rocksdb_edge enabled_edge;
	uint8_t ns_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t parent_before[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t parent_after[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	size_t count = 0;

	prepare_fixture_init(&f);
	prepare_fixture_write_child(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 f.temp, f.parent.birth_id, parent_before),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 f.temp, &f.ns, 2, records, &count,
				 &before_counter),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_int_eq(reffs_v4_rocksdb_publish_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_PUBLISH_NO_FAULT, &published),
			 0);
	ck_assert_uint_eq(published.phase, REFFS_V4_ROCKSDB_BIRTH_PUBLISHED);
	enabled_edge = f.edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_one_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &published,
				 &enabled_edge, f.root_bytes,
				 sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_CHILD_PUBLISHED, &cold),
			 0);
	ck_assert_uint_eq(cold.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(
		reffs_v4_rocksdb_namespace_probe_offline(f.temp, ns_bytes), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_binding_decode(
				 ns_bytes, sizeof(ns_bytes), &f.ns),
			 0);
	ck_assert_uint_eq(f.ns.phase, REFFS_V4_ROCKSDB_PREPARING);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 f.temp, f.parent.birth_id, parent_after),
			 0);
	ck_assert_mem_eq(parent_before, parent_after, sizeof(parent_before));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 f.temp, &f.ns, 2, records, &count,
				 &after_counter),
			 0);
	ck_assert_uint_eq(after_counter.high_water, before_counter.high_water);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_publish_child_refuses_reverse_order)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth_index published;
	struct reffs_v4_rocksdb_edge enabled_edge;
	struct reffs_v4_inode_record cold, sentinel;
	enum reffs_v4_rocksdb_child_inventory_state state = 99;
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];

	prepare_fixture_init(&f);
	prepare_fixture_write_child(&f);
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	published = f.child;
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&published, bytes),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(
				 published.birth_id, key),
			 0);
	fixture_put_key(f.ns_path, family_names, 5, (const char *)key,
			sizeof(key), bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	enabled_edge = f.edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	memset(&cold, 0xa5, sizeof(cold));
	sentinel = cold;
	ck_assert_int_eq(reffs_v4_rocksdb_one_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &published,
				 &enabled_edge, f.root_bytes,
				 sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_CHILD_PUBLISHED, &cold),
			 -EBADMSG);
	ck_assert_mem_eq(&cold, &sentinel, sizeof(cold));
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_classify_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.edge,
				 f.root_bytes, sizeof(f.root_bytes), &state,
				 &cold),
			 -EBADMSG);
	ck_assert_int_eq(state, 99);
	ck_assert_mem_eq(&cold, &sentinel, sizeof(cold));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_classifier_refuses_mixed_sb_phase)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_birth_index published, sentinel_index;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	struct reffs_v4_inode_record cold, sentinel_inode;
	enum reffs_v4_rocksdb_child_inventory_state state = 99;
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];

	prepare_fixture_init(&f);
	prepare_fixture_write_child(&f);
	memset(&published, 0xa5, sizeof(published));
	sentinel_index = published;
	ck_assert_int_eq(reffs_v4_rocksdb_publish_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.inode,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_SB,
				 &published),
			 -EIO);
	ck_assert_mem_eq(&published, &sentinel_index, sizeof(published));
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	memcpy(birth.store_id, f.child.store_id, 16);
	memcpy(birth.sb_uuid, f.child.sb_uuid, 16);
	memcpy(birth.birth_id, f.child.birth_id, 16);
	birth.sb_id = f.child.sb_id;
	birth.inode_no = f.child.inode_no;
	birth.revision = f.inode.revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_key_encode(f.child.inode_no, key), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, bytes), 0);
	fixture_put_key(f.sb_path, sb_family_names, 7, (const char *)key,
			sizeof(key), bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	memset(&cold, 0xa5, sizeof(cold));
	sentinel_inode = cold;
	ck_assert_int_eq(reffs_v4_rocksdb_classify_child_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &f.edge,
				 f.root_bytes, sizeof(f.root_bytes), &state,
				 &cold),
			 -EBADMSG);
	ck_assert_int_eq(state, 99);
	ck_assert_mem_eq(&cold, &sentinel_inode, sizeof(cold));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_publish_child_stops_have_exact_states)
{
	static const enum reffs_v4_rocksdb_publish_test_fault faults[] = {
		REFFS_V4_ROCKSDB_PUBLISH_FAIL_BEFORE_SB,
		REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_SB,
		REFFS_V4_ROCKSDB_PUBLISH_FAIL_SB_READBACK,
		REFFS_V4_ROCKSDB_PUBLISH_FAIL_BEFORE_NS,
		REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_NS,
		REFFS_V4_ROCKSDB_PUBLISH_FAIL_NS_READBACK,
	};

	for (unsigned int i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_birth_index result, sentinel;
		struct reffs_v4_rocksdb_birth_index expected_child;
		struct reffs_v4_rocksdb_edge expected_edge;
		struct reffs_v4_inode_record cold = { 0 };
		enum reffs_v4_rocksdb_child_inventory_state state;
		enum reffs_v4_rocksdb_child_inventory_state classified = 99;

		prepare_fixture_init(&f);
		prepare_fixture_write_child(&f);
		memset(&result, 0xa5, sizeof(result));
		sentinel = result;
		ck_assert_int_eq(reffs_v4_rocksdb_publish_child_disposable(
					 f.owner, &f.sb, &f.parent, &f.child,
					 &f.inode, &f.edge, f.root_bytes,
					 sizeof(f.root_bytes), faults[i],
					 &result),
				 -EIO);
		ck_assert_mem_eq(&result, &sentinel, sizeof(result));
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		expected_child = f.child;
		expected_edge = f.edge;
		if (i == 0)
			state = REFFS_V4_ROCKSDB_CHILD_PREPARED;
		else if (i < 4) {
			state = REFFS_V4_ROCKSDB_CHILD_SB_ENABLED;
			expected_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		} else {
			state = REFFS_V4_ROCKSDB_CHILD_PUBLISHED;
			expected_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
			expected_child.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_one_child_inventory_disposable(
				f.owner, &f.sb, &f.parent, &expected_child,
				&expected_edge, f.root_bytes,
				sizeof(f.root_bytes), state, &cold),
			0);
		ck_assert_uint_eq(cold.phase, i == 0 ?
						      REFFS_V4_INODE_PREPARING :
						      REFFS_V4_INODE_ENABLED);
		memset(&cold, 0xa5, sizeof(cold));
		ck_assert_int_eq(reffs_v4_rocksdb_classify_child_disposable(
					 f.owner, &f.sb, &f.parent, &f.child,
					 &f.edge, f.root_bytes,
					 sizeof(f.root_bytes), &classified,
					 &cold),
				 0);
		ck_assert_int_eq(classified, state);
		ck_assert_uint_eq(cold.phase, i == 0 ?
						      REFFS_V4_INODE_PREPARING :
						      REFFS_V4_INODE_ENABLED);
		prepare_fixture_destroy(&f);
	}
}
END_TEST

static void sibling_fixture_write(struct prepare_fixture *f,
				  struct reffs_v4_rocksdb_edge_member *members,
				  struct reffs_v4_inode_record *expected_inodes,
				  size_t member_count, size_t omit_edge_index)
{
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	struct reffs_v4_rocksdb_birth birth = { 0 };
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	size_t inode_len = 0, edge_len = 0;

	prepare_fixture_write_child(f);
	members[0].child = f->child;
	members[0].edge = f->edge;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(f->parent.birth_id,
							  f->edge.cookie,
							  members[0].key),
			 0);
	expected_inodes[0] = f->inode;
	reffs_v4_rocksdb_reservation_owner_close_disposable(f->owner);
	f->owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f->temp, &f->ns, member_count + 1, &f->owner),
			 0);
	memcpy(request.store_id, f->ns.store_id, 16);
	memcpy(request.sb_uuid, f->sb.sb_uuid, 16);
	request.sb_id = f->sb.sb_id;
	for (size_t member = 1; member < member_count; member++) {
		for (unsigned int i = 0; i < 16; i++)
			request.birth_id[i] = i + 0xc1 + 16 * (member - 1);
		request.inode_no = 9 + member;
		ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
					 f->owner, &request,
					 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT,
					 &members[member].child),
				 0);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f->owner);
		f->owner = NULL;
		members[member].edge = f->edge;
		memcpy(members[member].edge.child_birth_id,
		       members[member].child.birth_id, 16);
		members[member].edge.child_inode_no = request.inode_no;
		members[member].edge.cookie = 4 + member;
		members[member].edge.name_len = 5;
		memcpy(members[member].edge.name,
		       member == 1 ? "other" : "third", 5);
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 f->parent.birth_id,
					 members[member].edge.cookie,
					 members[member].key),
				 0);
		expected_inodes[member] = f->inode;
		memcpy(expected_inodes[member].file_id,
		       members[member].child.birth_id, 16);
		expected_inodes[member].inode_no = request.inode_no;
		ck_assert_int_eq(reffs_v4_inode_encode(
					 &expected_inodes[member], inode_bytes,
					 sizeof(inode_bytes), &inode_len),
				 0);
		inode_key[11] = request.inode_no;
		fixture_put_key_at(f->sb_path, sb_family_names, 7, 1,
				   (const char *)inode_key, sizeof(inode_key),
				   inode_bytes, inode_len);
		memcpy(birth.store_id, f->ns.store_id, 16);
		memcpy(birth.sb_uuid, f->sb.sb_uuid, 16);
		memcpy(birth.birth_id, members[member].child.birth_id, 16);
		birth.sb_id = f->sb.sb_id;
		birth.inode_no = request.inode_no;
		birth.revision = expected_inodes[member].revision;
		birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
		ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(
					 request.inode_no, birth_key),
				 0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_birth_encode(&birth, birth_bytes), 0);
		fixture_put_key(f->sb_path, sb_family_names, 7,
				(const char *)birth_key, sizeof(birth_key),
				birth_bytes, sizeof(birth_bytes));
		ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(
					 &members[member].edge, edge_bytes,
					 sizeof(edge_bytes), &edge_len),
				 0);
		if (member != omit_edge_index)
			fixture_put_key(f->sb_path, sb_family_names, 7,
					(const char *)members[member].key,
					sizeof(members[member].key), edge_bytes,
					edge_len);
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f->temp, &f->ns, member_count + 1, &f->owner),
			0);
	}
}

static void
two_child_fixture_write(struct prepare_fixture *f,
			struct reffs_v4_rocksdb_edge_member members[2],
			struct reffs_v4_inode_record expected_inodes[2],
			bool omit_edge)
{
	sibling_fixture_write(f, members, expected_inodes, 2,
			      omit_edge ? 1 : SIZE_MAX);
}

START_TEST(test_disposable_two_child_exact_inventory)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
	struct reffs_v4_inode_record expected[2], result[2];

	prepare_fixture_init(&f);
	two_child_fixture_write(&f, members, expected, false);
	ck_assert_int_eq(reffs_v4_rocksdb_two_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, members,
				 f.root_bytes, sizeof(f.root_bytes), result),
			 0);
	ck_assert_mem_eq(result, expected, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_two_child_refuses_missing_edge)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
	struct reffs_v4_inode_record expected[2], result[2], sentinel[2];

	prepare_fixture_init(&f);
	two_child_fixture_write(&f, members, expected, true);
	memset(result, 0xa5, sizeof(result));
	memcpy(sentinel, result, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_two_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, members,
				 f.root_bytes, sizeof(f.root_bytes), result),
			 -EBADMSG);
	ck_assert_mem_eq(result, sentinel, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_two_child_refuses_extra_and_mixed_rows)
{
	for (unsigned int mode = 0; mode < 3; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
		struct reffs_v4_inode_record expected[2], result[2];
		struct reffs_v4_inode_record sentinel[2];

		prepare_fixture_init(&f);
		two_child_fixture_write(&f, members, expected, false);
		if (mode == 0) {
			static const uint8_t extra[] = { 1 };

			reffs_v4_rocksdb_reservation_owner_close_disposable(
				f.owner);
			f.owner = NULL;
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 0,
					   "extra", 5, extra, sizeof(extra));
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_disposable(
					f.temp, &f.ns, 3, &f.owner),
				0);
		} else if (mode == 1) {
			members[1].edge.name_len = members[0].edge.name_len;
			memcpy(members[1].edge.name, members[0].edge.name,
			       members[0].edge.name_len);
		} else {
			members[1].edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		}
		memset(result, 0xa5, sizeof(result));
		memcpy(sentinel, result, sizeof(result));
		ck_assert_int_eq(
			reffs_v4_rocksdb_two_child_inventory_disposable(
				f.owner, &f.sb, &f.parent, members,
				f.root_bytes, sizeof(f.root_bytes), result),
			-EBADMSG);
		ck_assert_mem_eq(result, sentinel, sizeof(result));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_two_child_iterator_error)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
	struct reffs_v4_inode_record expected[2], result[2], sentinel[2];

	prepare_fixture_init(&f);
	two_child_fixture_write(&f, members, expected, false);
	memset(result, 0xa5, sizeof(result));
	memcpy(sentinel, result, sizeof(result));
	iter_error_calls = 0;
	inject_iter_error_skip = 1;
	injected_iter_errors = 0;
	inject_iter_error = true;
	ck_assert_int_eq(reffs_v4_rocksdb_two_child_inventory_disposable(
				 f.owner, &f.sb, &f.parent, members,
				 f.root_bytes, sizeof(f.root_bytes), result),
			 -EIO);
	inject_iter_error = false;
	inject_iter_error_skip = 0;
	ck_assert_uint_eq(injected_iter_errors, 1);
	ck_assert_mem_eq(result, sentinel, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_three_siblings_exact_inventory)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_edge_member members[3] = { 0 };
	struct reffs_v4_inode_record expected[3], result[3];

	prepare_fixture_init(&f);
	sibling_fixture_write(&f, members, expected, 3, SIZE_MAX);
	memset(result, 0xa5, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_root_sibling_inventory_disposable(
				 f.owner, &f.sb, &f.parent, members,
				 REFFS_V4_ROCKSDB_EDGE_SET_MAX + 1,
				 f.root_bytes, sizeof(f.root_bytes), result),
			 -EINVAL);
	for (size_t i = 0; i < sizeof(result); i++)
		ck_assert_uint_eq(((const uint8_t *)result)[i], 0xa5);
	ck_assert_int_eq(reffs_v4_rocksdb_root_sibling_inventory_disposable(
				 f.owner, &f.sb, &f.parent, members, 3,
				 f.root_bytes, sizeof(f.root_bytes), result),
			 0);
	ck_assert_mem_eq(result, expected, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_three_siblings_refuse_missing_and_extra)
{
	for (unsigned int mode = 0; mode < 2; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_edge_member members[3] = { 0 };
		struct reffs_v4_inode_record expected[3], result[3];
		struct reffs_v4_inode_record sentinel[3];

		prepare_fixture_init(&f);
		sibling_fixture_write(&f, members, expected, 3,
				      mode ? SIZE_MAX : 2);
		if (mode) {
			static const uint8_t extra[] = { 1 };

			reffs_v4_rocksdb_reservation_owner_close_disposable(
				f.owner);
			f.owner = NULL;
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 0,
					   "extra", 5, extra, sizeof(extra));
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_disposable(
					f.temp, &f.ns, 4, &f.owner),
				0);
		}
		memset(result, 0xa5, sizeof(result));
		memcpy(sentinel, result, sizeof(result));
		ck_assert_int_eq(
			reffs_v4_rocksdb_root_sibling_inventory_disposable(
				f.owner, &f.sb, &f.parent, members, 3,
				f.root_bytes, sizeof(f.root_bytes), result),
			-EBADMSG);
		ck_assert_mem_eq(result, sentinel, sizeof(result));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_three_siblings_refuse_mismatch)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_edge_member members[3] = { 0 };
	struct reffs_v4_rocksdb_edge changed;
	struct reffs_v4_inode_record expected[3], result[3], sentinel[3];
	uint8_t bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	size_t written = 0;

	prepare_fixture_init(&f);
	sibling_fixture_write(&f, members, expected, 3, SIZE_MAX);
	changed = members[2].edge;
	changed.name[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(&changed, bytes,
						      sizeof(bytes), &written),
			 0);
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	fixture_put_key(f.sb_path, sb_family_names, 7,
			(const char *)members[2].key, sizeof(members[2].key),
			bytes, written);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 4, &f.owner),
			 0);
	memset(result, 0xa5, sizeof(result));
	memcpy(sentinel, result, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_root_sibling_inventory_disposable(
				 f.owner, &f.sb, &f.parent, members, 3,
				 f.root_bytes, sizeof(f.root_bytes), result),
			 -EBADMSG);
	ck_assert_mem_eq(result, sentinel, sizeof(result));
	prepare_fixture_destroy(&f);
}
END_TEST

static void
nested_fixture_write(struct prepare_fixture *f,
		     struct reffs_v4_rocksdb_edge_member members[2],
		     struct reffs_v4_rocksdb_directory_inode *directory,
		     struct reffs_v4_inode_record *file)
{
	struct reffs_v4_rocksdb_birth_index file_index = { 0 };
	struct reffs_v4_rocksdb_birth_counter counter = { 0 };
	struct reffs_v4_rocksdb_birth birth = { 0 };
	uint8_t index_key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	size_t length;

	prepare_fixture_init(f);
	reffs_v4_rocksdb_reservation_owner_close_disposable(f->owner);
	f->owner = NULL;
	f->child.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(
				 f->child.birth_id, index_key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_index_encode(&f->child, index_bytes), 0);
	fixture_put_key(f->ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	file_index = f->child;
	for (unsigned int i = 0; i < 16; i++)
		file_index.birth_id[i] = i + 0xc1;
	file_index.inode_no = 11;
	file_index.allocation_serial = 3;
	file_index.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_key_encode(
				 file_index.birth_id, index_key),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_encode(&file_index,
							     index_bytes),
			 0);
	fixture_put_key(f->ns_path, family_names, 5, (const char *)index_key,
			sizeof(index_key), index_bytes, sizeof(index_bytes));
	memcpy(counter.store_id, f->ns.store_id, 16);
	counter.high_water = 3;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_encode(&counter,
							       counter_bytes),
			 0);
	fixture_put_key(f->ns_path, family_names, 5,
			REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			counter_bytes, sizeof(counter_bytes));
	memcpy(directory->store_id, f->ns.store_id, 16);
	memcpy(directory->sb_uuid, f->sb.sb_uuid, 16);
	memcpy(directory->birth_id, f->child.birth_id, 16);
	memcpy(directory->parent_birth_id, f->parent.birth_id, 16);
	directory->inode_no = 9;
	directory->revision = 1;
	directory->phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	directory->metadata.mode = S_IFDIR | 0750;
	directory->metadata.nlink = 2;
	directory->metadata.parent_ino = 7;
	ck_assert_int_eq(reffs_v4_rocksdb_directory_inode_encode(
				 directory, inode_bytes, sizeof(inode_bytes),
				 &length),
			 0);
	inode_key[11] = 9;
	fixture_put_key_at(f->sb_path, sb_family_names, 7, 1,
			   (const char *)inode_key, sizeof(inode_key),
			   inode_bytes, length);
	memcpy(birth.store_id, f->ns.store_id, 16);
	memcpy(birth.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(birth.birth_id, f->child.birth_id, 16);
	birth.sb_id = 1;
	birth.inode_no = 9;
	birth.revision = 1;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(9, birth_key), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, birth_bytes), 0);
	fixture_put_key(f->sb_path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_bytes, sizeof(birth_bytes));
	*file = f->inode;
	memcpy(file->file_id, file_index.birth_id, 16);
	file->inode_no = 11;
	file->metadata.parent_ino = 9;
	ck_assert_int_eq(reffs_v4_inode_encode(file, inode_bytes,
					       sizeof(inode_bytes), &length),
			 0);
	inode_key[11] = 11;
	fixture_put_key_at(f->sb_path, sb_family_names, 7, 1,
			   (const char *)inode_key, sizeof(inode_key),
			   inode_bytes, length);
	memcpy(birth.birth_id, file_index.birth_id, 16);
	birth.inode_no = 11;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(11, birth_key), 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, birth_bytes), 0);
	fixture_put_key(f->sb_path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_bytes, sizeof(birth_bytes));
	members[0].child = f->child;
	members[0].edge = f->edge;
	members[0].edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
				 f->parent.birth_id, members[0].edge.cookie,
				 members[0].key),
			 0);
	members[1].child = file_index;
	members[1].edge = f->edge;
	memcpy(members[1].edge.parent_birth_id, f->child.birth_id, 16);
	memcpy(members[1].edge.child_birth_id, file_index.birth_id, 16);
	members[1].edge.parent_inode_no = 9;
	members[1].edge.child_inode_no = 11;
	members[1].edge.cookie = 5;
	ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
				 f->child.birth_id, members[1].edge.cookie,
				 members[1].key),
			 0);
	for (unsigned int i = 0; i < 2; i++) {
		ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(
					 &members[i].edge, edge_bytes,
					 sizeof(edge_bytes), &length),
				 0);
		fixture_put_key(f->sb_path, sb_family_names, 7,
				(const char *)members[i].key,
				sizeof(members[i].key), edge_bytes, length);
	}
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f->temp, &f->ns, 3, &f->owner),
			 0);
}

START_TEST(test_disposable_nested_exact_inventory)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
	struct reffs_v4_rocksdb_directory_inode expected_dir = { 0 },
						observed_dir = { 0 };
	struct reffs_v4_inode_record expected_file = { 0 },
				     observed_file = { 0 };

	nested_fixture_write(&f, members, &expected_dir, &expected_file);
	ck_assert_int_eq(reffs_v4_rocksdb_nested_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &members[0],
				 &members[1], f.root_bytes,
				 sizeof(f.root_bytes), &observed_dir,
				 &observed_file),
			 0);
	ck_assert_mem_eq(&observed_dir, &expected_dir, sizeof(expected_dir));
	ck_assert_mem_eq(&observed_file, &expected_file, sizeof(expected_file));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_nested_refusal_controls)
{
	for (unsigned int mode = 0; mode < 6; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
		struct reffs_v4_rocksdb_directory_inode expected_dir = { 0 },
							observed_dir,
							sentinel_dir;
		struct reffs_v4_inode_record expected_file = { 0 },
					     observed_file, sentinel_file;
		uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };

		nested_fixture_write(&f, members, &expected_dir,
				     &expected_file);
		if (mode == 0 || mode == 1 || mode == 2) {
			static const uint8_t extra[] = { 1 };

			reffs_v4_rocksdb_reservation_owner_close_disposable(
				f.owner);
			f.owner = NULL;
			if (mode == 0) {
				inode_key[11] = 9;
				fixture_delete_key_at(f.sb_path,
						      sb_family_names, 7, 1,
						      inode_key,
						      sizeof(inode_key));
			} else if (mode == 1) {
				fixture_put_key_at(f.sb_path, sb_family_names,
						   7, 0, "extra", 5, extra,
						   sizeof(extra));
			} else {
				uint8_t key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
				uint8_t bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
				struct reffs_v4_rocksdb_edge cyclic =
					members[0].edge;
				size_t length;

				memcpy(cyclic.parent_birth_id,
				       members[1].child.birth_id, 16);
				cyclic.parent_inode_no = 11;
				cyclic.cookie = 6;
				ck_assert_int_eq(
					reffs_v4_rocksdb_edge_key_encode(
						cyclic.parent_birth_id,
						cyclic.cookie, key),
					0);
				ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(
							 &cyclic, bytes,
							 sizeof(bytes),
							 &length),
						 0);
				fixture_put_key(f.sb_path, sb_family_names, 7,
						(const char *)key, sizeof(key),
						bytes, length);
			}
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_disposable(
					f.temp, &f.ns, 3, &f.owner),
				0);
		} else if (mode == 3) {
			members[0].edge.child_birth_id[0] ^= 1;
		} else if (mode == 4) {
			members[1].edge.parent_birth_id[0] ^= 1;
		} else {
			inject_iter_error_skip = 1;
			iter_error_calls = injected_iter_errors = 0;
			inject_iter_error = true;
		}
		memset(&observed_dir, 0xa5, sizeof(observed_dir));
		memset(&observed_file, 0xa5, sizeof(observed_file));
		sentinel_dir = observed_dir;
		sentinel_file = observed_file;
		ck_assert_int_eq(reffs_v4_rocksdb_nested_inventory_disposable(
					 f.owner, &f.sb, &f.parent, &members[0],
					 &members[1], f.root_bytes,
					 sizeof(f.root_bytes), &observed_dir,
					 &observed_file),
				 mode == 5 ? -EIO : -EBADMSG);
		if (mode == 5) {
			inject_iter_error = false;
			inject_iter_error_skip = 0;
			ck_assert_uint_eq(injected_iter_errors, 1);
		}
		ck_assert_mem_eq(&observed_dir, &sentinel_dir,
				 sizeof(observed_dir));
		ck_assert_mem_eq(&observed_file, &sentinel_file,
				 sizeof(observed_file));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

static struct reffs_v4_rocksdb_directory_inode
prepared_directory(const struct prepare_fixture *f)
{
	struct reffs_v4_rocksdb_directory_inode directory = { 0 };

	memcpy(directory.store_id, f->ns.store_id, 16);
	memcpy(directory.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(directory.birth_id, f->child.birth_id, 16);
	memcpy(directory.parent_birth_id, f->parent.birth_id, 16);
	directory.inode_no = f->child.inode_no;
	directory.revision = 1;
	directory.phase = REFFS_V4_ROCKSDB_DIR_PREPARING;
	directory.metadata.mode = S_IFDIR | 0750;
	directory.metadata.nlink = 2;
	directory.metadata.parent_ino = f->parent.inode_no;
	return directory;
}

static size_t prepare_fixture_set_root_v2(
	struct prepare_fixture *f,
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN],
	bool stale_sidecar)
{
	struct reffs_v4_rocksdb_root_inode_v2 root = { 0 };
	struct reffs_v4_rocksdb_birth birth = { 0 };
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	size_t root_len;

	reffs_v4_rocksdb_reservation_owner_close_disposable(f->owner);
	f->owner = NULL;
	memcpy(root.inode.store_id, f->ns.store_id, 16);
	memcpy(root.inode.sb_uuid, f->sb.sb_uuid, 16);
	memcpy(root.inode.birth_id, f->parent.birth_id, 16);
	memcpy(root.inode.parent_birth_id, f->parent.birth_id, 16);
	root.inode.inode_no = f->parent.inode_no;
	root.inode.revision = 2;
	root.inode.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	root.inode.metadata.mode = S_IFDIR | 0750;
	root.inode.metadata.nlink = 2;
	root.inode.metadata.parent_ino = f->parent.inode_no;
	root.inode.metadata.changeid = 2;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, root_bytes,
				 REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN, &root_len),
			 0);
	inode_key[11] = f->parent.inode_no;
	fixture_put_key_at(f->sb_path, sb_family_names, 7, 1,
			   (const char *)inode_key, sizeof(inode_key),
			   root_bytes, root_len);
	memcpy(birth.store_id, f->parent.store_id, 16);
	memcpy(birth.sb_uuid, f->parent.sb_uuid, 16);
	memcpy(birth.birth_id, f->parent.birth_id, 16);
	birth.sb_id = f->parent.sb_id;
	birth.inode_no = f->parent.inode_no;
	birth.revision = stale_sidecar ? 1 : root.inode.revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(f->parent.inode_no,
							   birth_key),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_encode(&birth, birth_bytes), 0);
	fixture_put_key(f->sb_path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_bytes, sizeof(birth_bytes));
	return root_len;
}

START_TEST(test_disposable_nested_inventory_root_v2)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
		struct reffs_v4_rocksdb_directory_inode expected_dir = { 0 };
		struct reffs_v4_rocksdb_directory_inode observed_dir,
			sentinel_dir;
		struct reffs_v4_rocksdb_root_inode_v2 root;
		struct reffs_v4_inode_record expected_file = { 0 };
		struct reffs_v4_inode_record observed_file, sentinel_file;
		uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
		uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
		size_t root_len, inode_len;

		nested_fixture_write(&f, members, &expected_dir,
				     &expected_file);
		root_len =
			prepare_fixture_set_root_v2(&f, root_bytes, mode == 2);
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
					 root_bytes, root_len, &root),
				 0);
		if (mode != 1)
			root.inode.metadata.nlink = 3;
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
					 &root, root_bytes, sizeof(root_bytes),
					 &root_len),
				 0);
		inode_key[11] = f.parent.inode_no;
		fixture_put_key_at(f.sb_path, sb_family_names, 7, 1,
				   (const char *)inode_key, sizeof(inode_key),
				   root_bytes, root_len);
		if (mode == 3) {
			expected_dir.metadata.nlink = 3;
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_inode_encode(
					&expected_dir, inode_bytes,
					sizeof(inode_bytes), &inode_len),
				0);
			inode_key[11] = f.child.inode_no;
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 1,
					   (const char *)inode_key,
					   sizeof(inode_key), inode_bytes,
					   inode_len);
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 3, &f.owner),
			0);
		memset(&observed_dir, 0xa5, sizeof(observed_dir));
		memset(&observed_file, 0xa5, sizeof(observed_file));
		sentinel_dir = observed_dir;
		sentinel_file = observed_file;
		ck_assert_int_eq(reffs_v4_rocksdb_nested_inventory_disposable(
					 f.owner, &f.sb, &f.parent, &members[0],
					 &members[1], root_bytes, root_len,
					 &observed_dir, &observed_file),
				 mode ? -EBADMSG : 0);
		if (mode) {
			ck_assert_mem_eq(&observed_dir, &sentinel_dir,
					 sizeof(observed_dir));
			ck_assert_mem_eq(&observed_file, &sentinel_file,
					 sizeof(observed_file));
		} else {
			ck_assert_mem_eq(&observed_dir, &expected_dir,
					 sizeof(observed_dir));
			ck_assert_mem_eq(&observed_file, &expected_file,
					 sizeof(observed_file));
		}
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_nested_file_prewrite_inventory)
{
	for (unsigned int mode = 0; mode < 5; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_directory_inode directory, observed;
		struct reffs_v4_rocksdb_directory_inode sentinel;
		struct reffs_v4_rocksdb_root_inode_v2 after;
		struct reffs_v4_rocksdb_birth_index published, file_index;
		struct reffs_v4_rocksdb_reservation_request request = { 0 };
		struct reffs_v4_rocksdb_edge enabled_edge;
		uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t after_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		size_t before_len, after_len;

		prepare_fixture_init(&f);
		before_len =
			prepare_fixture_set_root_v2(&f, before_bytes, false);
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
					 before_bytes, before_len, &after),
				 0);
		after.inode.revision++;
		after.inode.metadata.nlink++;
		after.inode.metadata.changeid++;
		after.inode.metadata.times[2].seconds++;
		after.inode.metadata.times[3].seconds++;
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
					 &after, after_bytes,
					 sizeof(after_bytes), &after_len),
				 0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 3, &f.owner),
			0);
		directory = prepared_directory(&f);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_prepare_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&f.edge, before_bytes, before_len,
				REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
			0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_enable_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&f.edge, before_bytes, before_len, after_bytes,
				after_len,
				REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
			0);
		directory.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
		enabled_edge = f.edge;
		enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_publish_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&enabled_edge, after_bytes, after_len,
				REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_NO_FAULT,
				&published),
			0);
		memcpy(request.store_id, f.ns.store_id, 16);
		memcpy(request.sb_uuid, f.sb.sb_uuid, 16);
		for (unsigned int i = 0; i < 16; i++)
			request.birth_id[i] = i + 0xc1;
		request.sb_id = f.child.sb_id;
		request.inode_no = 11;
		ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
					 f.owner, &request,
					 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT,
					 &file_index),
				 0);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		if (mode == 2) {
			static const uint8_t extra[] = { 1 };

			fixture_put_key_at(f.sb_path, sb_family_names, 7, 0,
					   "unexpected", 10, extra,
					   sizeof(extra));
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 3, &f.owner),
			0);
		if (mode == 1)
			file_index.allocation_serial++;
		if (mode == 3)
			directory.metadata.changeid++;
		if (mode == 4) {
			after.inode.metadata.changeid++;
			ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
						 &after, after_bytes,
						 sizeof(after_bytes),
						 &after_len),
					 0);
		}
		memset(&observed, 0xa5, sizeof(observed));
		sentinel = observed;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_prewrite_inventory_disposable(
				f.owner, &f.sb, &f.parent, &published,
				&file_index, &enabled_edge, &directory,
				after_bytes, after_len, &observed),
			mode ? -EBADMSG : 0);
		if (mode)
			ck_assert_mem_eq(&observed, &sentinel,
					 sizeof(observed));
		else
			ck_assert_mem_eq(&observed, &directory,
					 sizeof(observed));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

struct nested_file_fixture {
	struct prepare_fixture f;
	struct reffs_v4_rocksdb_directory_inode directory;
	struct reffs_v4_rocksdb_birth_index published_directory;
	struct reffs_v4_rocksdb_birth_index reserved_file;
	struct reffs_v4_rocksdb_edge root_edge;
	struct reffs_v4_rocksdb_edge file_edge;
	struct reffs_v4_inode_record file_inode;
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	size_t root_len;
};

static void nested_file_fixture_init(struct nested_file_fixture *n)
{
	struct prepare_fixture *f = &n->f;
	struct reffs_v4_rocksdb_reservation_request request = { 0 };
	struct reffs_v4_rocksdb_root_inode_v2 after;
	uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	size_t before_len;

	prepare_fixture_init(f);
	before_len = prepare_fixture_set_root_v2(f, before_bytes, false);
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
				 before_bytes, before_len, &after),
			 0);
	after.inode.revision++;
	after.inode.metadata.nlink++;
	after.inode.metadata.changeid++;
	after.inode.metadata.times[2].seconds++;
	after.inode.metadata.times[3].seconds++;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &after, n->root_bytes, sizeof(n->root_bytes),
				 &n->root_len),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f->temp, &f->ns, 3, &f->owner),
			 0);
	n->directory = prepared_directory(f);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_v2_prepare_disposable(
				 f->owner, &f->sb, &f->parent, &f->child,
				 &n->directory, &f->edge, before_bytes,
				 before_len,
				 REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_directory_v2_enable_disposable(
				 f->owner, &f->sb, &f->parent, &f->child,
				 &n->directory, &f->edge, before_bytes,
				 before_len, n->root_bytes, n->root_len,
				 REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
			 0);
	n->directory.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	n->root_edge = f->edge;
	n->root_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_directory_v2_publish_disposable(
				 f->owner, &f->sb, &f->parent, &f->child,
				 &n->directory, &n->root_edge, n->root_bytes,
				 n->root_len,
				 REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_NO_FAULT,
				 &n->published_directory),
			 0);
	memcpy(request.store_id, f->ns.store_id, 16);
	memcpy(request.sb_uuid, f->sb.sb_uuid, 16);
	for (unsigned int i = 0; i < 16; i++)
		request.birth_id[i] = i + 0xc1;
	request.sb_id = f->child.sb_id;
	request.inode_no = 11;
	ck_assert_int_eq(reffs_v4_rocksdb_reserve_birth_disposable(
				 f->owner, &request,
				 REFFS_V4_ROCKSDB_RESERVE_NO_FAULT,
				 &n->reserved_file),
			 0);
	n->file_inode = f->inode;
	memcpy(n->file_inode.file_id, n->reserved_file.birth_id, 16);
	n->file_inode.inode_no = n->reserved_file.inode_no;
	n->file_inode.metadata.parent_ino = n->published_directory.inode_no;
	n->file_edge = f->edge;
	memcpy(n->file_edge.parent_birth_id, n->published_directory.birth_id,
	       16);
	memcpy(n->file_edge.child_birth_id, n->reserved_file.birth_id, 16);
	n->file_edge.parent_inode_no = n->published_directory.inode_no;
	n->file_edge.child_inode_no = n->reserved_file.inode_no;
	n->file_edge.cookie = 5;
}

START_TEST(test_disposable_nested_file_prepare_cuts)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct nested_file_fixture n = { 0 };
		struct reffs_v4_rocksdb_birth prepared, sentinel;
		struct reffs_v4_rocksdb_edge_member root_member, file_member;
		struct reffs_v4_rocksdb_directory_inode cold_directory;
		struct reffs_v4_inode_record cold_file;
		int expected = mode ? -EIO : 0;

		nested_file_fixture_init(&n);
		memset(&prepared, 0xa5, sizeof(prepared));
		sentinel = prepared;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_prepare_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				(enum reffs_v4_rocksdb_nested_file_prepare_fault)
					mode,
				&prepared),
			expected);
		if (mode) {
			ck_assert_mem_eq(&prepared, &sentinel,
					 sizeof(prepared));
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_prepare_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&n.file_inode, &n.file_edge,
					REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT,
					&prepared),
				-EIO);
		} else {
			ck_assert_uint_eq(prepared.phase,
					  REFFS_V4_ROCKSDB_BIRTH_PREPARING);
			ck_assert_mem_eq(prepared.birth_id,
					 n.reserved_file.birth_id, 16);
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(n.f.owner);
		n.f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				n.f.temp, &n.f.ns, 3, &n.f.owner),
			0);
		if (mode == 1) {
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_prewrite_inventory_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&cold_directory),
				0);
		} else {
			root_member = (struct reffs_v4_rocksdb_edge_member){
				.child = n.published_directory,
				.edge = n.root_edge,
			};
			file_member = (struct reffs_v4_rocksdb_edge_member){
				.child = n.reserved_file,
				.edge = n.file_edge,
			};
			ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
						 n.f.parent.birth_id,
						 n.root_edge.cookie,
						 root_member.key),
					 0);
			ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
						 n.published_directory.birth_id,
						 n.file_edge.cookie,
						 file_member.key),
					 0);
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_inventory_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&root_member, &file_member,
					n.root_bytes, n.root_len,
					&cold_directory, &cold_file),
				0);
			ck_assert_mem_eq(&cold_directory, &n.directory,
					 sizeof(cold_directory));
			ck_assert_mem_eq(&cold_file, &n.file_inode,
					 sizeof(cold_file));
		}
		prepare_fixture_destroy(&n.f);
	}
}
END_TEST

START_TEST(test_disposable_nested_file_enable_cuts)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct nested_file_fixture n = { 0 };
		struct reffs_v4_rocksdb_birth prepared, enabled, sentinel;
		struct reffs_v4_rocksdb_edge_member root_member, file_member;
		struct reffs_v4_rocksdb_directory_inode cold_directory;
		struct reffs_v4_inode_record cold_file, expected_file;
		int expected = mode ? -EIO : 0;

		nested_file_fixture_init(&n);
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_prepare_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT,
				&prepared),
			0);
		memset(&enabled, 0xa5, sizeof(enabled));
		sentinel = enabled;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_enable_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				(enum reffs_v4_rocksdb_nested_file_enable_fault)
					mode,
				&enabled),
			expected);
		if (mode) {
			ck_assert_mem_eq(&enabled, &sentinel, sizeof(enabled));
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_enable_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&n.file_inode, &n.file_edge,
					REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_NO_FAULT,
					&enabled),
				-EIO);
		} else {
			ck_assert_uint_eq(enabled.phase,
					  REFFS_V4_ROCKSDB_BIRTH_ENABLED);
			ck_assert_mem_eq(enabled.birth_id,
					 n.reserved_file.birth_id, 16);
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(n.f.owner);
		n.f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				n.f.temp, &n.f.ns, 3, &n.f.owner),
			0);
		root_member = (struct reffs_v4_rocksdb_edge_member){
			.child = n.published_directory,
			.edge = n.root_edge,
		};
		file_member = (struct reffs_v4_rocksdb_edge_member){
			.child = n.reserved_file,
			.edge = n.file_edge,
		};
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 n.f.parent.birth_id,
					 n.root_edge.cookie, root_member.key),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 n.published_directory.birth_id,
					 n.file_edge.cookie, file_member.key),
				 0);
		expected_file = n.file_inode;
		if (mode != 1) {
			file_member.edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
			expected_file.phase = REFFS_V4_INODE_ENABLED;
		}
		ck_assert_int_eq(reffs_v4_rocksdb_nested_inventory_disposable(
					 n.f.owner, &n.f.sb, &n.f.parent,
					 &root_member, &file_member,
					 n.root_bytes, n.root_len,
					 &cold_directory, &cold_file),
				 0);
		ck_assert_mem_eq(&cold_directory, &n.directory,
				 sizeof(cold_directory));
		ck_assert_mem_eq(&cold_file, &expected_file, sizeof(cold_file));
		prepare_fixture_destroy(&n.f);
	}
}
END_TEST

START_TEST(test_disposable_nested_file_publish_cuts)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct nested_file_fixture n = { 0 };
		struct reffs_v4_rocksdb_birth prepared, enabled;
		struct reffs_v4_rocksdb_birth_index published, sentinel;
		struct reffs_v4_rocksdb_birth_index records[3];
		struct reffs_v4_rocksdb_birth_counter counter;
		struct reffs_v4_rocksdb_edge_member root_member, file_member;
		struct reffs_v4_rocksdb_directory_inode cold_directory;
		struct reffs_v4_inode_record cold_file;
		size_t count = 0;
		int expected = mode ? -EIO : 0;

		nested_file_fixture_init(&n);
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_prepare_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT,
				&prepared),
			0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_enable_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_NO_FAULT,
				&enabled),
			0);
		n.file_inode.phase = REFFS_V4_INODE_ENABLED;
		n.file_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		memset(&published, 0xa5, sizeof(published));
		sentinel = published;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_publish_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				(enum reffs_v4_rocksdb_nested_file_publish_fault)
					mode,
				&published),
			expected);
		if (mode) {
			ck_assert_mem_eq(&published, &sentinel,
					 sizeof(published));
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_publish_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&n.file_inode, &n.file_edge,
					REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_NO_FAULT,
					&published),
				-EIO);
		} else {
			ck_assert_uint_eq(published.phase,
					  REFFS_V4_ROCKSDB_BIRTH_PUBLISHED);
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(n.f.owner);
		n.f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				n.f.temp, &n.f.ns, 3, &n.f.owner),
			0);
		root_member = (struct reffs_v4_rocksdb_edge_member){
			.child = n.published_directory,
			.edge = n.root_edge,
		};
		file_member = (struct reffs_v4_rocksdb_edge_member){
			.child = n.reserved_file,
			.edge = n.file_edge,
		};
		if (mode != 1)
			file_member.child.phase =
				REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 n.f.parent.birth_id,
					 n.root_edge.cookie, root_member.key),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 n.published_directory.birth_id,
					 n.file_edge.cookie, file_member.key),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_nested_inventory_disposable(
					 n.f.owner, &n.f.sb, &n.f.parent,
					 &root_member, &file_member,
					 n.root_bytes, n.root_len,
					 &cold_directory, &cold_file),
				 0);
		ck_assert_mem_eq(&cold_directory, &n.directory,
				 sizeof(cold_directory));
		ck_assert_mem_eq(&cold_file, &n.file_inode, sizeof(cold_file));
		ck_assert_int_eq(
			reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				n.f.temp, &n.f.ns, 3, records, &count,
				&counter),
			0);
		ck_assert_uint_eq(count, 3);
		ck_assert_uint_eq(counter.high_water,
				  n.reserved_file.allocation_serial);
		prepare_fixture_destroy(&n.f);
	}
}
END_TEST

START_TEST(test_disposable_nested_file_cold_classifier)
{
	for (unsigned int mode = 0; mode < 5; mode++) {
		struct nested_file_fixture n = { 0 };
		struct reffs_v4_rocksdb_birth prepared, enabled;
		struct reffs_v4_rocksdb_birth_index published;
		struct reffs_v4_inode_record enabled_file;
		struct reffs_v4_rocksdb_edge enabled_edge;
		enum reffs_v4_rocksdb_nested_file_cold_state state;
		uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];

		nested_file_fixture_init(&n);
		if (mode >= 1) {
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_prepare_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&n.file_inode, &n.file_edge,
					REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT,
					&prepared),
				0);
		}
		if (mode >= 2 && mode <= 3) {
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_enable_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&n.file_inode, &n.file_edge,
					REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_NO_FAULT,
					&enabled),
				0);
		}
		if (mode == 3) {
			enabled_file = n.file_inode;
			enabled_file.phase = REFFS_V4_INODE_ENABLED;
			enabled_edge = n.file_edge;
			enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_publish_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&enabled_file, &enabled_edge,
					REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_NO_FAULT,
					&published),
				0);
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(n.f.owner);
		n.f.owner = NULL;
		if (mode == 4) {
			ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
						 n.published_directory.birth_id,
						 n.file_edge.cookie, edge_key),
					 0);
			fixture_delete_key_at(n.f.sb_path, sb_family_names, 7,
					      6, edge_key, sizeof(edge_key));
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				n.f.temp, &n.f.ns, 3, &n.f.owner),
			0);
		state = (enum reffs_v4_rocksdb_nested_file_cold_state)99;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_classify_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				&state),
			mode == 4 ? -EBADMSG : 0);
		if (mode == 4) {
			ck_assert_int_eq(state, 99);
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_file_classify_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory,
					&n.reserved_file, &n.root_edge,
					&n.directory, n.root_bytes, n.root_len,
					&n.file_inode, &n.file_edge, &state),
				-EIO);
		} else {
			ck_assert_int_eq(state, (int)mode);
		}
		prepare_fixture_destroy(&n.f);
	}
}
END_TEST

START_TEST(test_disposable_nested_store_enable_cuts)
{
	for (unsigned int mode = 0; mode < 5; mode++) {
		struct nested_file_fixture n = { 0 };
		struct reffs_v4_rocksdb_birth prepared, enabled;
		struct reffs_v4_rocksdb_birth_index published;
		struct reffs_v4_rocksdb_edge_member root_member, file_member;
		struct reffs_v4_rocksdb_directory_inode cold_directory;
		struct reffs_v4_inode_record cold_file;
		struct reffs_v4_rocksdb_binding result, sentinel;
		struct reffs_v4_rocksdb_binding preparing_ns;
		struct reffs_v4_rocksdb_birth_counter counter;
		struct reffs_v4_rocksdb_birth_index records[3];
		size_t count = 0;
		int ret;

		nested_file_fixture_init(&n);
		preparing_ns = n.f.ns;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_prepare_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT,
				&prepared),
			0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_enable_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_NO_FAULT,
				&enabled),
			0);
		n.file_inode.phase = REFFS_V4_INODE_ENABLED;
		n.file_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		ck_assert_int_eq(
			reffs_v4_rocksdb_nested_file_publish_disposable(
				n.f.owner, &n.f.sb, &n.f.parent,
				&n.published_directory, &n.reserved_file,
				&n.root_edge, &n.directory, n.root_bytes,
				n.root_len, &n.file_inode, &n.file_edge,
				REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_NO_FAULT,
				&published),
			0);
		if (mode == 4) {
			static const uint8_t extra[] = { 0x71 };

			reffs_v4_rocksdb_reservation_owner_close_disposable(
				n.f.owner);
			n.f.owner = NULL;
			fixture_put_key_at(n.f.sb_path, sb_family_names, 7, 1,
					   "unexpected", 10, extra,
					   sizeof(extra));
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_disposable(
					n.f.temp, &n.f.ns, 3, &n.f.owner),
				0);
		}
		memset(&result, 0xa5, sizeof(result));
		sentinel = result;
		ret = reffs_v4_rocksdb_store_enable_nested_disposable(
			n.f.owner, &n.f.sb, &n.f.parent, &n.published_directory,
			&published, &n.root_edge, &n.file_edge, &n.directory,
			&n.file_inode, n.root_bytes, n.root_len,
			mode == 4 ?
				REFFS_V4_ROCKSDB_STORE_ENABLE_NO_FAULT :
				(enum reffs_v4_rocksdb_store_enable_fault)mode,
			&result);
		if (mode == 4)
			ck_assert_int_ne(ret, 0);
		else
			ck_assert_int_eq(ret, mode ? -EIO : 0);
		if (mode) {
			ck_assert_mem_eq(&result, &sentinel, sizeof(result));
			ck_assert_int_eq(
				reffs_v4_rocksdb_store_enable_nested_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&n.published_directory, &published,
					&n.root_edge, &n.file_edge,
					&n.directory, &n.file_inode,
					n.root_bytes, n.root_len,
					REFFS_V4_ROCKSDB_STORE_ENABLE_NO_FAULT,
					&result),
				-EIO);
		} else {
			ck_assert_uint_eq(result.phase,
					  REFFS_V4_ROCKSDB_ENABLED);
			ck_assert_uint_eq(result.revision, n.f.sb.revision);
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(n.f.owner);
		n.f.owner = NULL;
		if (mode != 1 && mode != 4) {
			n.f.ns.phase = REFFS_V4_ROCKSDB_ENABLED;
		}
		{
			uint16_t observed_phase = UINT16_MAX;

			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_phase_disposable(
					n.f.temp, &preparing_ns, 3, &n.f.owner,
					&observed_phase),
				0);
			ck_assert_uint_eq(observed_phase, n.f.ns.phase);
		}
		root_member = (struct reffs_v4_rocksdb_edge_member){
			.child = n.published_directory,
			.edge = n.root_edge,
		};
		file_member = (struct reffs_v4_rocksdb_edge_member){
			.child = published,
			.edge = n.file_edge,
		};
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 n.f.parent.birth_id,
					 n.root_edge.cookie, root_member.key),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
					 n.published_directory.birth_id,
					 n.file_edge.cookie, file_member.key),
				 0);
		if (mode != 4) {
			ck_assert_int_eq(
				reffs_v4_rocksdb_nested_inventory_disposable(
					n.f.owner, &n.f.sb, &n.f.parent,
					&root_member, &file_member,
					n.root_bytes, n.root_len,
					&cold_directory, &cold_file),
				0);
			ck_assert_mem_eq(&cold_directory, &n.directory,
					 sizeof(cold_directory));
			ck_assert_mem_eq(&cold_file, &n.file_inode,
					 sizeof(cold_file));
		}
		{
			struct reffs_v4_rocksdb_reservation_owner *reopened =
				NULL;
			struct reffs_v4_rocksdb_directory_inode directory,
				old_directory;
			struct reffs_v4_inode_record file, old_file;
			uint16_t phase = UINT16_MAX;

			memset(&directory, 0xa5, sizeof(directory));
			memset(&file, 0xa5, sizeof(file));
			old_directory = directory;
			old_file = file;
			reffs_v4_rocksdb_reservation_owner_close_disposable(
				n.f.owner);
			n.f.owner = NULL;
			ret = reffs_v4_rocksdb_store_reopen_nested_disposable(
				n.f.temp, &preparing_ns, 3, &n.f.sb,
				&n.f.parent, &root_member, &file_member,
				n.root_bytes, n.root_len, &reopened, &phase,
				&directory, &file);
			if (mode == 4) {
				ck_assert_int_ne(ret, 0);
				ck_assert_ptr_null(reopened);
				ck_assert_uint_eq(phase, UINT16_MAX);
				ck_assert_mem_eq(&directory, &old_directory,
						 sizeof(directory));
				ck_assert_mem_eq(&file, &old_file,
						 sizeof(file));
			} else {
				ck_assert_int_eq(ret, 0);
				ck_assert_ptr_nonnull(reopened);
				ck_assert_uint_eq(phase, n.f.ns.phase);
				ck_assert_mem_eq(&directory, &n.directory,
						 sizeof(directory));
				ck_assert_mem_eq(&file, &n.file_inode,
						 sizeof(file));
				n.f.owner = reopened;
			}
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				n.f.temp, &n.f.ns, 3, records, &count,
				&counter),
			0);
		ck_assert_uint_eq(count, 3);
		ck_assert_uint_eq(counter.high_water,
				  published.allocation_serial);
		if (mode == 0) {
			struct reffs_v4_rocksdb_reservation_request request = {
				0
			};
			struct reffs_v4_rocksdb_birth_index refused_birth,
				birth_before;
			struct reffs_v4_rocksdb_binding wrong = preparing_ns;
			struct reffs_v4_rocksdb_reservation_owner *refused =
				NULL;
			static const uint8_t malformed[] = { 0x31 };
			uint16_t observed_phase = UINT16_MAX;

			memcpy(request.store_id, n.f.ns.store_id, 16);
			memcpy(request.sb_uuid, n.f.sb.sb_uuid, 16);
			memset(request.birth_id, 0x61, 16);
			request.sb_id = n.f.sb.sb_id;
			request.inode_no = 12;
			memset(&refused_birth, 0xa5, sizeof(refused_birth));
			birth_before = refused_birth;
			ck_assert_int_eq(
				reffs_v4_rocksdb_reserve_birth_disposable(
					n.f.owner, &request,
					REFFS_V4_ROCKSDB_RESERVE_NO_FAULT,
					&refused_birth),
				-EINVAL);
			ck_assert_mem_eq(&refused_birth, &birth_before,
					 sizeof(refused_birth));
			reffs_v4_rocksdb_reservation_owner_close_disposable(
				n.f.owner);
			n.f.owner = NULL;
			wrong.state_id[0] ^= 1;
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_phase_disposable(
					n.f.temp, &wrong, 3, &refused,
					&observed_phase),
				-EXDEV);
			ck_assert_ptr_null(refused);
			ck_assert_uint_eq(observed_phase, UINT16_MAX);
			fixture_put_key_at(n.f.ns_path, family_names, 5, 4,
					   REFFS_V4_ROCKSDB_NS_KEY,
					   sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1,
					   malformed, sizeof(malformed));
			ck_assert_int_ne(
				reffs_v4_rocksdb_reservation_owner_open_phase_disposable(
					n.f.temp, &preparing_ns, 3, &refused,
					&observed_phase),
				0);
			ck_assert_ptr_null(refused);
			ck_assert_uint_eq(observed_phase, UINT16_MAX);
		}
		prepare_fixture_destroy(&n.f);
	}
}
END_TEST

START_TEST(test_disposable_directory_v2_prewrite_inventory)
{
	for (unsigned int mode = 0; mode < 3; mode++) {
		struct prepare_fixture f = { 0 };
		uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		static const uint8_t extra[] = { 0x51 };
		size_t root_len;
		int expected = mode == 0 ? 0 : -EBADMSG;

		prepare_fixture_init(&f);
		root_len =
			prepare_fixture_set_root_v2(&f, root_bytes, mode == 1);
		if (mode == 2)
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 2,
					   "unexpected", 10, extra,
					   sizeof(extra));
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_prewrite_inventory_disposable(
				f.owner, &f.sb, &f.parent, &f.child, root_bytes,
				root_len),
			expected);
		if (expected)
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_prewrite_inventory_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					root_bytes, root_len),
				-EIO);
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_directory_v2_prepare_cuts)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_directory_inode prepared, cold;
		uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
		struct reffs_v4_rocksdb_birth_index observed;
		size_t root_len;
		int expected = mode == 0 ? 0 : -EIO;

		prepare_fixture_init(&f);
		root_len = prepare_fixture_set_root_v2(&f, root_bytes, false);
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		prepared = prepared_directory(&f);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_prepare_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &prepared,
				&f.edge, root_bytes, root_len,
				(enum reffs_v4_rocksdb_directory_v2_prepare_fault)
					mode),
			expected);
		if (mode)
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_prepare_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&prepared, &f.edge, root_bytes,
					root_len,
					REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
				-EIO);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
					 f.temp, f.child.birth_id, index_bytes),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
					 index_bytes, sizeof(index_bytes),
					 &observed),
				 0);
		ck_assert_uint_eq(observed.phase,
				  REFFS_V4_ROCKSDB_BIRTH_RESERVED);
		if (mode == 1) {
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_prewrite_inventory_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					root_bytes, root_len),
				0);
		} else {
			ck_assert_int_eq(
				reffs_v4_rocksdb_one_directory_inventory_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&f.edge, root_bytes, root_len,
					REFFS_V4_ROCKSDB_CHILD_PREPARED, &cold),
				0);
			ck_assert_mem_eq(&cold, &prepared, sizeof(prepared));
		}
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_directory_v2_enable_cuts)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_directory_inode prepared, cold;
		struct reffs_v4_rocksdb_root_inode_v2 after;
		struct reffs_v4_rocksdb_edge expected_edge;
		struct reffs_v4_rocksdb_birth_index observed;
		uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t after_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
		size_t before_len, after_len;
		int expected = mode == 0 ? 0 : -EIO;

		prepare_fixture_init(&f);
		before_len =
			prepare_fixture_set_root_v2(&f, before_bytes, false);
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		prepared = prepared_directory(&f);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_prepare_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &prepared,
				&f.edge, before_bytes, before_len,
				REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
			0);
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
					 before_bytes, before_len, &after),
				 0);
		after.inode.revision++;
		after.inode.metadata.nlink++;
		after.inode.metadata.changeid++;
		after.inode.metadata.times[2].seconds++;
		after.inode.metadata.times[3].seconds++;
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
					 &after, after_bytes,
					 sizeof(after_bytes), &after_len),
				 0);
		if (mode == 0) {
			after.inode.metadata.nlink++;
			ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
						 &after, after_bytes,
						 sizeof(after_bytes),
						 &after_len),
					 0);
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_enable_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&prepared, &f.edge, before_bytes,
					before_len, after_bytes, after_len,
					REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
				-EBADMSG);
			after.inode.metadata.nlink--;
			ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
						 &after, after_bytes,
						 sizeof(after_bytes),
						 &after_len),
					 0);
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_enable_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &prepared,
				&f.edge, before_bytes, before_len, after_bytes,
				after_len,
				(enum reffs_v4_rocksdb_directory_v2_enable_fault)
					mode),
			expected);
		if (mode)
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_enable_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&prepared, &f.edge, before_bytes,
					before_len, after_bytes, after_len,
					REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
				-EIO);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
					 f.temp, f.child.birth_id, index_bytes),
				 0);
		ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
					 index_bytes, sizeof(index_bytes),
					 &observed),
				 0);
		ck_assert_uint_eq(observed.phase,
				  REFFS_V4_ROCKSDB_BIRTH_RESERVED);
		expected_edge = f.edge;
		if (mode != 1) {
			expected_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
			prepared.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_one_directory_inventory_disposable(
				f.owner, &f.sb, &f.parent, &f.child,
				&expected_edge,
				mode == 1 ? before_bytes : after_bytes,
				mode == 1 ? before_len : after_len,
				mode == 1 ? REFFS_V4_ROCKSDB_CHILD_PREPARED :
					    REFFS_V4_ROCKSDB_CHILD_SB_ENABLED,
				&cold),
			0);
		ck_assert_mem_eq(&cold, &prepared, sizeof(prepared));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_directory_v2_publish_cuts)
{
	for (unsigned int mode = 0; mode < 4; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_directory_inode directory, cold;
		struct reffs_v4_rocksdb_root_inode_v2 after;
		struct reffs_v4_rocksdb_edge enabled_edge;
		struct reffs_v4_rocksdb_birth_index published, sentinel;
		struct reffs_v4_rocksdb_birth_index expected_child;
		uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t after_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		size_t before_len, after_len;
		int expected = mode == 0 ? 0 : -EIO;

		prepare_fixture_init(&f);
		before_len =
			prepare_fixture_set_root_v2(&f, before_bytes, false);
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		directory = prepared_directory(&f);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_prepare_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&f.edge, before_bytes, before_len,
				REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
			0);
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
					 before_bytes, before_len, &after),
				 0);
		after.inode.revision++;
		after.inode.metadata.nlink++;
		after.inode.metadata.changeid++;
		after.inode.metadata.times[2].seconds++;
		after.inode.metadata.times[3].seconds++;
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
					 &after, after_bytes,
					 sizeof(after_bytes), &after_len),
				 0);
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_enable_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&f.edge, before_bytes, before_len, after_bytes,
				after_len,
				REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
			0);
		directory.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
		enabled_edge = f.edge;
		enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		memset(&published, 0xa5, sizeof(published));
		sentinel = published;
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_publish_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&enabled_edge, after_bytes, after_len,
				(enum reffs_v4_rocksdb_directory_v2_publish_fault)
					mode,
				&published),
			expected);
		if (mode) {
			ck_assert_mem_eq(&published, &sentinel,
					 sizeof(published));
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_publish_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&directory, &enabled_edge, after_bytes,
					after_len,
					REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_NO_FAULT,
					&published),
				-EIO);
		} else {
			ck_assert_uint_eq(published.phase,
					  REFFS_V4_ROCKSDB_BIRTH_PUBLISHED);
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		expected_child = f.child;
		if (mode != 1)
			expected_child.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
		ck_assert_int_eq(
			reffs_v4_rocksdb_one_directory_inventory_disposable(
				f.owner, &f.sb, &f.parent, &expected_child,
				&enabled_edge, after_bytes, after_len,
				mode == 1 ? REFFS_V4_ROCKSDB_CHILD_SB_ENABLED :
					    REFFS_V4_ROCKSDB_CHILD_PUBLISHED,
				&cold),
			0);
		ck_assert_mem_eq(&cold, &directory, sizeof(directory));
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_directory_v2_cold_classification)
{
	for (unsigned int mode = 0; mode < 6; mode++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_directory_inode directory;
		struct reffs_v4_rocksdb_root_inode_v2 after;
		struct reffs_v4_rocksdb_edge enabled_edge;
		struct reffs_v4_rocksdb_birth_index published;
		enum reffs_v4_rocksdb_directory_v2_cold_state state;
		uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t after_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
		uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
		uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
		static const uint8_t extra[] = { 0x53 };
		size_t before_len, after_len, edge_len;

		prepare_fixture_init(&f);
		before_len =
			prepare_fixture_set_root_v2(&f, before_bytes, false);
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		directory = prepared_directory(&f);
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
					 before_bytes, before_len, &after),
				 0);
		after.inode.revision++;
		after.inode.metadata.nlink++;
		after.inode.metadata.changeid++;
		after.inode.metadata.times[2].seconds++;
		after.inode.metadata.times[3].seconds++;
		ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
					 &after, after_bytes,
					 sizeof(after_bytes), &after_len),
				 0);
		if (mode == 1 || mode == 2 || mode == 3 || mode == 4)
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_prepare_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&directory, &f.edge, before_bytes,
					before_len,
					REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
				0);
		if (mode == 2 || mode == 3)
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_enable_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&directory, &f.edge, before_bytes,
					before_len, after_bytes, after_len,
					REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
				0);
		if (mode == 3) {
			directory.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
			enabled_edge = f.edge;
			enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_publish_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&directory, &enabled_edge, after_bytes,
					after_len,
					REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_NO_FAULT,
					&published),
				0);
			directory.phase = REFFS_V4_ROCKSDB_DIR_PREPARING;
		}
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		if (mode == 4) {
			enabled_edge = f.edge;
			enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
			ck_assert_int_eq(reffs_v4_rocksdb_edge_encode(
						 &enabled_edge, edge_bytes,
						 sizeof(edge_bytes), &edge_len),
					 0);
			ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
						 f.parent.birth_id,
						 f.edge.cookie, edge_key),
					 0);
			fixture_put_key(f.sb_path, sb_family_names, 7,
					(const char *)edge_key,
					sizeof(edge_key), edge_bytes, edge_len);
		} else if (mode == 5) {
			fixture_put_key_at(f.sb_path, sb_family_names, 7, 2,
					   "unexpected", 10, extra,
					   sizeof(extra));
		}
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		state = (enum reffs_v4_rocksdb_directory_v2_cold_state)99;
		ck_assert_int_eq(
			reffs_v4_rocksdb_directory_v2_classify_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &directory,
				&f.edge, before_bytes, before_len, after_bytes,
				after_len, &state),
			mode < 4 ? 0 : -EBADMSG);
		if (mode < 4)
			ck_assert_int_eq(state, mode);
		else
			ck_assert_int_eq(state, 99);
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_directory_v2_classify_writer_cuts)
{
	for (unsigned int stage = 0; stage < 3; stage++) {
		for (unsigned int fault = 1; fault < 4; fault++) {
			struct prepare_fixture f = { 0 };
			struct reffs_v4_rocksdb_directory_inode prepared;
			struct reffs_v4_rocksdb_root_inode_v2 after;
			enum reffs_v4_rocksdb_directory_v2_cold_state state;
			uint8_t before_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
			uint8_t after_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
			size_t before_len, after_len;
			unsigned int expected;

			prepare_fixture_init(&f);
			before_len = prepare_fixture_set_root_v2(
				&f, before_bytes, false);
			ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_decode(
						 before_bytes, before_len,
						 &after),
					 0);
			after.inode.revision++;
			after.inode.metadata.nlink++;
			after.inode.metadata.changeid++;
			after.inode.metadata.times[2].seconds++;
			after.inode.metadata.times[3].seconds++;
			ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
						 &after, after_bytes,
						 sizeof(after_bytes),
						 &after_len),
					 0);
			prepared = prepared_directory(&f);
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_disposable(
					f.temp, &f.ns, 2, &f.owner),
				0);
			if (stage == 0) {
				ck_assert_int_eq(
					reffs_v4_rocksdb_directory_v2_prepare_disposable(
						f.owner, &f.sb, &f.parent,
						&f.child, &prepared, &f.edge,
						before_bytes, before_len,
						fault),
					-EIO);
				expected =
					fault == 1 ?
						REFFS_V4_ROCKSDB_DIR_V2_COLD_EMPTY :
						REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED;
			} else {
				ck_assert_int_eq(
					reffs_v4_rocksdb_directory_v2_prepare_disposable(
						f.owner, &f.sb, &f.parent,
						&f.child, &prepared, &f.edge,
						before_bytes, before_len,
						REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT),
					0);
				if (stage == 1) {
					ck_assert_int_eq(
						reffs_v4_rocksdb_directory_v2_enable_disposable(
							f.owner, &f.sb,
							&f.parent, &f.child,
							&prepared, &f.edge,
							before_bytes,
							before_len, after_bytes,
							after_len, fault),
						-EIO);
					expected =
						fault == 1 ?
							REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED :
							REFFS_V4_ROCKSDB_DIR_V2_COLD_SB_ENABLED;
				} else {
					struct reffs_v4_rocksdb_edge
						enabled_edge = f.edge;
					struct reffs_v4_rocksdb_birth_index
						result;

					ck_assert_int_eq(
						reffs_v4_rocksdb_directory_v2_enable_disposable(
							f.owner, &f.sb,
							&f.parent, &f.child,
							&prepared, &f.edge,
							before_bytes,
							before_len, after_bytes,
							after_len,
							REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT),
						0);
					prepared.phase =
						REFFS_V4_ROCKSDB_DIR_ENABLED;
					enabled_edge.phase =
						REFFS_V4_ROCKSDB_EDGE_ENABLED;
					ck_assert_int_eq(
						reffs_v4_rocksdb_directory_v2_publish_disposable(
							f.owner, &f.sb,
							&f.parent, &f.child,
							&prepared,
							&enabled_edge,
							after_bytes, after_len,
							fault, &result),
						-EIO);
					prepared.phase =
						REFFS_V4_ROCKSDB_DIR_PREPARING;
					expected =
						fault == 1 ?
							REFFS_V4_ROCKSDB_DIR_V2_COLD_SB_ENABLED :
							REFFS_V4_ROCKSDB_DIR_V2_COLD_PUBLISHED;
				}
			}
			reffs_v4_rocksdb_reservation_owner_close_disposable(
				f.owner);
			f.owner = NULL;
			ck_assert_int_eq(
				reffs_v4_rocksdb_reservation_owner_open_disposable(
					f.temp, &f.ns, 2, &f.owner),
				0);
			state = (enum reffs_v4_rocksdb_directory_v2_cold_state)99;
			ck_assert_int_eq(
				reffs_v4_rocksdb_directory_v2_classify_disposable(
					f.owner, &f.sb, &f.parent, &f.child,
					&prepared, &f.edge, before_bytes,
					before_len, after_bytes, after_len,
					&state),
				0);
			ck_assert_uint_eq(state, expected);
			prepare_fixture_destroy(&f);
		}
	}
}
END_TEST

START_TEST(test_disposable_publish_directory_success)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_directory_inode prepared, cold = { 0 };
	struct reffs_v4_rocksdb_birth_index published = { 0 };
	struct reffs_v4_rocksdb_edge enabled_edge;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth_index records[2];
	size_t count = 0;

	prepare_fixture_init(&f);
	prepared = prepared_directory(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &published),
			 0);
	ck_assert_uint_eq(published.phase, REFFS_V4_ROCKSDB_BIRTH_PUBLISHED);
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	enabled_edge = f.edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_one_directory_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &published,
				 &enabled_edge, f.root_bytes,
				 sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_CHILD_PUBLISHED, &cold),
			 0);
	prepared.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	ck_assert_mem_eq(&cold, &prepared, sizeof(prepared));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
				 f.temp, &f.ns, 2, records, &count, &counter),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(counter.high_water, f.child.allocation_serial);
	ck_assert_uint_eq(f.ns.phase, REFFS_V4_ROCKSDB_PREPARING);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_directory_inventory_root_v2)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_directory_inode prepared, cold, sentinel;
	struct reffs_v4_rocksdb_root_inode_v2 root = { 0 };
	struct reffs_v4_rocksdb_birth parent_birth = { 0 };
	struct reffs_v4_rocksdb_birth_index published = { 0 };
	struct reffs_v4_rocksdb_edge enabled_edge;
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
	size_t root_len;

	prepare_fixture_init(&f);
	prepared = prepared_directory(&f);
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &published),
			 0);
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	memcpy(root.inode.store_id, f.ns.store_id, 16);
	memcpy(root.inode.sb_uuid, f.sb.sb_uuid, 16);
	memcpy(root.inode.birth_id, f.parent.birth_id, 16);
	memcpy(root.inode.parent_birth_id, f.parent.birth_id, 16);
	root.inode.inode_no = f.parent.inode_no;
	root.inode.revision = 2;
	root.inode.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	root.inode.metadata.mode = S_IFDIR | 0750;
	root.inode.metadata.nlink = 3;
	root.inode.metadata.parent_ino = f.parent.inode_no;
	root.inode.metadata.changeid = 2;
	ck_assert_int_eq(reffs_v4_rocksdb_root_inode_v2_encode(
				 &root, root_bytes, sizeof(root_bytes),
				 &root_len),
			 0);
	inode_key[11] = f.parent.inode_no;
	fixture_put_key_at(f.sb_path, sb_family_names, 7, 1,
			   (const char *)inode_key, sizeof(inode_key),
			   root_bytes, root_len);
	memcpy(parent_birth.store_id, f.parent.store_id, 16);
	memcpy(parent_birth.sb_uuid, f.parent.sb_uuid, 16);
	memcpy(parent_birth.birth_id, f.parent.birth_id, 16);
	parent_birth.sb_id = f.parent.sb_id;
	parent_birth.inode_no = f.parent.inode_no;
	parent_birth.revision = root.inode.revision;
	parent_birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(f.parent.inode_no,
							   birth_key),
			 0);
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_encode(&parent_birth, birth_bytes), 0);
	fixture_put_key(f.sb_path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_bytes, sizeof(birth_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	enabled_edge = f.edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_one_directory_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &published,
				 &enabled_edge, root_bytes, root_len,
				 REFFS_V4_ROCKSDB_CHILD_PUBLISHED, &cold),
			 0);
	prepared.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	ck_assert_mem_eq(&cold, &prepared, sizeof(prepared));
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	parent_birth.revision--;
	ck_assert_int_eq(
		reffs_v4_rocksdb_birth_encode(&parent_birth, birth_bytes), 0);
	fixture_put_key(f.sb_path, sb_family_names, 7, (const char *)birth_key,
			sizeof(birth_key), birth_bytes, sizeof(birth_bytes));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	memset(&cold, 0xa5, sizeof(cold));
	sentinel = cold;
	ck_assert_int_eq(reffs_v4_rocksdb_one_directory_inventory_disposable(
				 f.owner, &f.sb, &f.parent, &published,
				 &enabled_edge, root_bytes, root_len,
				 REFFS_V4_ROCKSDB_CHILD_PUBLISHED, &cold),
			 -EBADMSG);
	ck_assert_mem_eq(&cold, &sentinel, sizeof(cold));
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_publish_directory_cut_states)
{
	static const enum reffs_v4_rocksdb_directory_publish_test_fault
		faults[] = {
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_BEFORE_PREPARE,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_PREPARE,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_PREPARE_READBACK,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_ENABLE,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_ENABLE_READBACK,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_BEFORE_NS,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_NS,
			REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_NS_READBACK,
		};

	for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
		struct prepare_fixture f = { 0 };
		struct reffs_v4_rocksdb_directory_inode prepared, cold;
		struct reffs_v4_rocksdb_birth_index result, sentinel, expected;
		struct reffs_v4_rocksdb_edge edge;
		enum reffs_v4_rocksdb_child_inventory_state state;

		prepare_fixture_init(&f);
		prepared = prepared_directory(&f);
		memset(&result, 0xa5, sizeof(result));
		sentinel = result;
		ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
					 f.owner, &f.sb, &f.parent, &f.child,
					 &prepared, &f.edge, f.root_bytes,
					 sizeof(f.root_bytes), faults[i],
					 &result),
				 -EIO);
		ck_assert_mem_eq(&result, &sentinel, sizeof(result));
		ck_assert_int_eq(
			reffs_v4_rocksdb_publish_directory_disposable(
				f.owner, &f.sb, &f.parent, &f.child, &prepared,
				&f.edge, f.root_bytes, sizeof(f.root_bytes),
				REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT, &result),
			-EIO);
		reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
		f.owner = NULL;
		ck_assert_int_eq(
			reffs_v4_rocksdb_reservation_owner_open_disposable(
				f.temp, &f.ns, 2, &f.owner),
			0);
		expected = f.child;
		edge = f.edge;
		if (i == 0) {
			uint8_t bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
			uint8_t inode_key[12] = { 'i', 'n', 'o', ':' };
			uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
			uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];

			ck_assert_int_eq(
				reffs_v4_rocksdb_birth_index_probe_offline(
					f.temp, f.child.birth_id, bytes),
				0);
			ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
						 bytes, sizeof(bytes),
						 &expected),
					 0);
			ck_assert_uint_eq(expected.phase,
					  REFFS_V4_ROCKSDB_BIRTH_RESERVED);
			inode_key[11] = f.child.inode_no;
			ck_assert_int_eq(reffs_v4_rocksdb_birth_key_encode(
						 f.child.inode_no, birth_key),
					 0);
			ck_assert_int_eq(reffs_v4_rocksdb_edge_key_encode(
						 f.parent.birth_id,
						 f.edge.cookie, edge_key),
					 0);
			fixture_assert_key_absent_at(f.sb_path, sb_family_names,
						     7, 1, inode_key,
						     sizeof(inode_key));
			fixture_assert_key_absent_at(f.sb_path, sb_family_names,
						     7, 6, birth_key,
						     sizeof(birth_key));
			fixture_assert_key_absent_at(f.sb_path, sb_family_names,
						     7, 6, edge_key,
						     sizeof(edge_key));
			prepare_fixture_destroy(&f);
			continue;
		}
		if (i < 3)
			state = REFFS_V4_ROCKSDB_CHILD_PREPARED;
		else if (i < 6) {
			state = REFFS_V4_ROCKSDB_CHILD_SB_ENABLED;
			edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		} else {
			state = REFFS_V4_ROCKSDB_CHILD_PUBLISHED;
			expected.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
			edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		}
		memset(&cold, 0xa5, sizeof(cold));
		ck_assert_int_eq(
			reffs_v4_rocksdb_one_directory_inventory_disposable(
				f.owner, &f.sb, &f.parent, &expected, &edge,
				f.root_bytes, sizeof(f.root_bytes), state,
				&cold),
			0);
		ck_assert_uint_eq(cold.phase,
				  i < 3 ? REFFS_V4_ROCKSDB_DIR_PREPARING :
					  REFFS_V4_ROCKSDB_DIR_ENABLED);
		prepare_fixture_destroy(&f);
	}
}
END_TEST

START_TEST(test_disposable_publish_directory_refuses_identity_and_extra_row)
{
	static const uint8_t extra[] = { 0x51 };
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_directory_inode prepared;
	struct reffs_v4_rocksdb_birth_index result, sentinel;
	uint8_t child_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];

	prepare_fixture_init(&f);
	prepared = prepared_directory(&f);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	prepared.parent_birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	prepared.parent_birth_id[0] ^= 1;
	prepared.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &result),
			 -EINVAL);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	prepared.phase = REFFS_V4_ROCKSDB_DIR_PREPARING;
	reffs_v4_rocksdb_reservation_owner_close_disposable(f.owner);
	f.owner = NULL;
	fixture_put_key_at(f.sb_path, sb_family_names, 7, 2, "unexpected", 10,
			   extra, sizeof(extra));
	ck_assert_int_eq(reffs_v4_rocksdb_reservation_owner_open_disposable(
				 f.temp, &f.ns, 2, &f.owner),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_probe_offline(
				 f.temp, f.child.birth_id, child_bytes),
			 0);
	ck_assert_int_eq(reffs_v4_rocksdb_birth_index_decode(
				 child_bytes, sizeof(child_bytes), &result),
			 0);
	ck_assert_uint_eq(result.phase, REFFS_V4_ROCKSDB_BIRTH_RESERVED);
	prepare_fixture_destroy(&f);
}
END_TEST

START_TEST(test_disposable_publish_directory_iterator_error)
{
	struct prepare_fixture f = { 0 };
	struct reffs_v4_rocksdb_directory_inode prepared;
	struct reffs_v4_rocksdb_birth_index result, sentinel;

	prepare_fixture_init(&f);
	prepared = prepared_directory(&f);
	memset(&result, 0xa5, sizeof(result));
	sentinel = result;
	iter_error_calls = 0;
	inject_iter_error_skip = 1; /* Namespace scan, then per-SB scan. */
	injected_iter_errors = 0;
	inject_iter_error = true;
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &result),
			 -EIO);
	inject_iter_error = false;
	inject_iter_error_skip = 0;
	ck_assert_uint_eq(injected_iter_errors, 1);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_rocksdb_publish_directory_disposable(
				 f.owner, &f.sb, &f.parent, &f.child, &prepared,
				 &f.edge, f.root_bytes, sizeof(f.root_bytes),
				 REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT,
				 &result),
			 -EIO);
	prepare_fixture_destroy(&f);
}
END_TEST

static Suite *probe_suite(void)
{
	Suite *suite = suite_create("offline V4 RocksDB namespace probe");
	TCase *core = tcase_create("read only existing family");
	TCase *store_enable = tcase_create("nested store enable");
	tcase_set_timeout(core, 30);
	tcase_set_timeout(store_enable, 30);

	tcase_add_test(
		core,
		test_offline_probe_requires_existing_family_and_exact_value);
	tcase_add_test(
		core, test_offline_sb_probe_requires_exact_existing_family_set);
	tcase_add_test(
		core,
		test_offline_probe_snapshot_rejects_cross_db_identity_mismatch);
	tcase_add_test(core, test_offline_birth_probe_exact_existing_key);
	tcase_add_test(core, test_offline_birth_inventory_one_snapshot);
	tcase_add_test(core, test_offline_birth_index_probe_exact_existing_key);
	tcase_add_test(core,
		       test_offline_birth_index_and_sidecar_join_two_databases);
	tcase_add_test(core, test_offline_birth_counter_inventory_one_snapshot);
	tcase_add_test(core, test_disposable_reservation_owner_and_exact_retry);
	tcase_add_test(core,
		       test_disposable_reservation_failure_poison_and_recovery);
	tcase_add_test(
		core,
		test_disposable_reservation_exhausted_counter_refuses_write);
	tcase_add_test(core, test_disposable_reservation_gap_remains_consumed);
	tcase_add_test(core, test_disposable_prepare_child_cold_join);
	tcase_add_test(core,
		       test_disposable_prepare_child_failure_is_uncertain);
	tcase_add_test(core, test_disposable_prepare_child_refuses_overwrite);
	tcase_add_test(core,
		       test_disposable_prepare_child_requires_retained_parent);
	tcase_add_test(core, test_disposable_prepare_child_requires_sb_owner);
	tcase_add_test(core,
		       test_disposable_prepare_child_rejects_wrong_root_birth);
	tcase_add_test(core, test_disposable_one_child_exact_inventory);
	tcase_add_test(core,
		       test_disposable_one_child_inventory_refuses_bad_set);
	tcase_add_test(
		core,
		test_disposable_one_child_inventory_iterator_error_dominates);
	tcase_add_test(
		core,
		test_disposable_child_classifier_iterator_error_dominates);
	tcase_add_test(core, test_disposable_publish_child_ordered_success);
	tcase_add_test(core,
		       test_disposable_publish_child_refuses_reverse_order);
	tcase_add_test(core, test_disposable_classifier_refuses_mixed_sb_phase);
	tcase_add_test(core,
		       test_disposable_publish_child_stops_have_exact_states);
	tcase_add_test(core, test_disposable_two_child_exact_inventory);
	tcase_add_test(core, test_disposable_two_child_refuses_missing_edge);
	tcase_add_test(core,
		       test_disposable_two_child_refuses_extra_and_mixed_rows);
	tcase_add_test(core, test_disposable_two_child_iterator_error);
	tcase_add_test(core, test_disposable_three_siblings_exact_inventory);
	tcase_add_test(core,
		       test_disposable_three_siblings_refuse_missing_and_extra);
	tcase_add_test(core, test_disposable_three_siblings_refuse_mismatch);
	tcase_add_test(core, test_disposable_nested_exact_inventory);
	tcase_add_test(core, test_disposable_nested_refusal_controls);
	tcase_add_test(core, test_disposable_nested_inventory_root_v2);
	tcase_add_test(core, test_disposable_nested_file_prewrite_inventory);
	tcase_add_test(core, test_disposable_nested_file_prepare_cuts);
	tcase_add_test(core, test_disposable_nested_file_enable_cuts);
	tcase_add_test(core, test_disposable_nested_file_publish_cuts);
	tcase_add_test(core, test_disposable_nested_file_cold_classifier);
	tcase_add_test(store_enable, test_disposable_nested_store_enable_cuts);
	tcase_add_test(core, test_disposable_publish_directory_success);
	tcase_add_test(core, test_disposable_directory_v2_prewrite_inventory);
	tcase_add_test(core, test_disposable_directory_v2_prepare_cuts);
	tcase_add_test(core, test_disposable_directory_v2_enable_cuts);
	tcase_add_test(core, test_disposable_directory_v2_publish_cuts);
	tcase_add_test(core, test_disposable_directory_v2_cold_classification);
	tcase_add_test(core, test_disposable_directory_v2_classify_writer_cuts);
	tcase_add_test(core, test_disposable_directory_inventory_root_v2);
	tcase_add_test(core, test_disposable_publish_directory_cut_states);
	tcase_add_test(
		core,
		test_disposable_publish_directory_refuses_identity_and_extra_row);
	tcase_add_test(core, test_disposable_publish_directory_iterator_error);
	tcase_add_test(core,
		       test_current_v1_six_family_open_refuses_v4_sidecar);
	suite_add_tcase(suite, core);
	suite_add_tcase(suite, store_enable);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(probe_suite());
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
