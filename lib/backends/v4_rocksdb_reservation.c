/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rocksdb/c.h>

#include "reffs/v4_rocksdb_birth_counter.h"
#include "reffs/v4_rocksdb_probe.h"
#include "reffs/v4_rocksdb_reservation.h"
#include "reffs/v4_rocksdb_root_inode.h"
#include "reffs/v4_rocksdb_root_inode_v2.h"

#include "rocksdb_keys.h"

static const char *const namespace_families[5] = {
	"default",
	"registry",
	"clients",
	"incarnations",
	REFFS_V4_ROCKSDB_NS_FAMILY,
};

struct reffs_v4_rocksdb_reservation_owner {
	char *state_dir;
	char db_path[PATH_MAX];
	int dirfd;
	int dbdirfd;
	int sbdirfd;
	uint64_t pinned_sb_id;
	struct stat pinned_sb_identity;
	struct stat state_identity;
	struct stat db_identity;
	struct reffs_v4_rocksdb_binding binding;
	struct reffs_v4_rocksdb_birth_index *records;
	size_t max_records;
	pthread_mutex_t op_mutex;
	bool mutex_ready;
	bool poisoned;
};

struct reservation_db {
	rocksdb_t *db;
	rocksdb_options_t *opts;
	rocksdb_readoptions_t *ropts;
	rocksdb_writeoptions_t *wopts;
	rocksdb_column_family_handle_t *handles[5];
};

static bool same_file(const struct stat *left, const struct stat *right)
{
	return left->st_dev == right->st_dev && left->st_ino == right->st_ino &&
	       S_ISDIR(right->st_mode);
}

static int disposable_marker_check(int dirfd)
{
	static const char expected[] =
		REFFS_V4_ROCKSDB_DISPOSABLE_MARKER_CONTENT;
	char bytes[sizeof(expected) - 1];
	struct stat st;
	int fd, ret = -EBADMSG;

	fd = openat(dirfd, REFFS_V4_ROCKSDB_DISPOSABLE_MARKER,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
	    (st.st_mode & 077) || st.st_size != sizeof(expected) - 1)
		goto out;
	if (pread(fd, bytes, sizeof(bytes), 0) == sizeof(bytes) &&
	    !memcmp(bytes, expected, sizeof(bytes)))
		ret = 0;
out:
	close(fd);
	return ret;
}

static int
owner_path_check(const struct reffs_v4_rocksdb_reservation_owner *owner)
{
	struct stat held_state, path_state, held_db, path_db;
	int ret;

	ret = disposable_marker_check(owner->dirfd);
	if (ret)
		return ret;

	if (fstat(owner->dirfd, &held_state) ||
	    stat(owner->state_dir, &path_state) ||
	    fstat(owner->dbdirfd, &held_db) ||
	    fstatat(owner->dirfd, "namespace.rocksdb", &path_db,
		    AT_SYMLINK_NOFOLLOW))
		return -ESTALE;
	if (!same_file(&owner->state_identity, &held_state) ||
	    !same_file(&owner->state_identity, &path_state) ||
	    !same_file(&owner->db_identity, &held_db) ||
	    !same_file(&owner->db_identity, &path_db))
		return -ESTALE;
	return 0;
}

static int owner_scan(struct reffs_v4_rocksdb_reservation_owner *owner,
		      size_t *count,
		      struct reffs_v4_rocksdb_birth_counter *counter)
{
	int ret = owner_path_check(owner);

	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_counter_inventory_probe_offline(
		owner->state_dir, &owner->binding, owner->max_records,
		owner->records, count, counter);
	if (ret)
		return ret;
	return owner_path_check(owner);
}

void reffs_v4_rocksdb_reservation_owner_close_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner)
{
	if (!owner)
		return;
	if (owner->sbdirfd >= 0)
		close(owner->sbdirfd);
	if (owner->dbdirfd >= 0)
		close(owner->dbdirfd);
	if (owner->dirfd >= 0)
		close(owner->dirfd);
	if (owner->mutex_ready)
		pthread_mutex_destroy(&owner->op_mutex);
	free(owner->records);
	free(owner->state_dir);
	free(owner);
}

static int reservation_owner_open_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records,
	struct reffs_v4_rocksdb_reservation_owner **owner_out,
	uint16_t *observed_phase)
{
	struct reffs_v4_rocksdb_reservation_owner *owner = NULL;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_binding observed, candidate;
	uint8_t binding_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t observed_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	size_t count;
	int n, ret;

	if (!state_dir || !*state_dir || !expected_binding || !owner_out ||
	    !max_records || max_records > SIZE_MAX / sizeof(*owner->records) ||
	    (observed_phase &&
	     (expected_binding->phase != REFFS_V4_ROCKSDB_PREPARING ||
	      expected_binding->revision != 1)))
		return -EINVAL;
	ret = reffs_v4_rocksdb_binding_encode(expected_binding, binding_bytes);
	if (ret)
		return ret;
	owner = calloc(1, sizeof(*owner));
	if (!owner)
		return -ENOMEM;
	owner->dirfd = owner->dbdirfd = owner->sbdirfd = -1;
	ret = pthread_mutex_init(&owner->op_mutex, NULL);
	if (ret) {
		ret = -ret;
		goto out;
	}
	owner->mutex_ready = true;
	owner->state_dir = realpath(state_dir, NULL);
	if (!owner->state_dir) {
		ret = -errno;
		goto out;
	}
	owner->dirfd = open(owner->state_dir,
			    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (owner->dirfd < 0) {
		ret = -errno;
		goto out;
	}
	if (fstat(owner->dirfd, &owner->state_identity)) {
		ret = -errno;
		goto out;
	}
	if (owner->state_identity.st_uid != geteuid() ||
	    (owner->state_identity.st_mode & 077)) {
		ret = -EACCES;
		goto out;
	}
	if (flock(owner->dirfd, LOCK_EX | LOCK_NB)) {
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
		goto out;
	}
	ret = disposable_marker_check(owner->dirfd);
	if (ret)
		goto out;
	owner->dbdirfd =
		openat(owner->dirfd, "namespace.rocksdb",
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (owner->dbdirfd < 0) {
		ret = -errno;
		goto out;
	}
	if (fstat(owner->dbdirfd, &owner->db_identity)) {
		ret = -errno;
		goto out;
	}
	n = snprintf(owner->db_path, sizeof(owner->db_path),
		     "%s/namespace.rocksdb", owner->state_dir);
	if (n < 0 || (size_t)n >= sizeof(owner->db_path)) {
		ret = -ENAMETOOLONG;
		goto out;
	}
	owner->binding = *expected_binding;
	if (observed_phase) {
		ret = owner_path_check(owner);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_namespace_probe_offline(owner->state_dir,
							       observed_bytes);
		if (ret)
			goto out;
		ret = owner_path_check(owner);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_binding_decode(
			observed_bytes, sizeof(observed_bytes), &observed);
		if (ret)
			goto out;
		candidate = *expected_binding;
		candidate.phase = observed.phase;
		ret = reffs_v4_rocksdb_binding_encode(&candidate,
						      binding_bytes);
		if (ret)
			goto out;
		if (memcmp(binding_bytes, observed_bytes,
			   sizeof(binding_bytes))) {
			ret = -EXDEV;
			goto out;
		}
		owner->binding = observed;
	}
	owner->max_records = max_records;
	owner->records = calloc(max_records, sizeof(*owner->records));
	if (!owner->records) {
		ret = -ENOMEM;
		goto out;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto out;
	if (observed_phase)
		*observed_phase = owner->binding.phase;
	*owner_out = owner;
	return 0;
out:
	reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
	return ret;
}

int reffs_v4_rocksdb_reservation_owner_open_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_binding,
	size_t max_records,
	struct reffs_v4_rocksdb_reservation_owner **owner_out)
{
	return reservation_owner_open_disposable(state_dir, expected_binding,
						 max_records, owner_out, NULL);
}

int reffs_v4_rocksdb_reservation_owner_open_phase_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_preparing,
	size_t max_records,
	struct reffs_v4_rocksdb_reservation_owner **owner_out,
	uint16_t *observed_phase)
{
	if (!observed_phase)
		return -EINVAL;
	return reservation_owner_open_disposable(state_dir, expected_preparing,
						 max_records, owner_out,
						 observed_phase);
}

static void reservation_db_close(struct reservation_db *rw)
{
	for (size_t i = 0; i < 5; i++)
		if (rw->handles[i])
			rocksdb_column_family_handle_destroy(rw->handles[i]);
	if (rw->db)
		rocksdb_close(rw->db);
	if (rw->wopts)
		rocksdb_writeoptions_destroy(rw->wopts);
	if (rw->ropts)
		rocksdb_readoptions_destroy(rw->ropts);
	if (rw->opts)
		rocksdb_options_destroy(rw->opts);
	memset(rw, 0, sizeof(*rw));
}

static int
reservation_db_open(const struct reffs_v4_rocksdb_reservation_owner *owner,
		    struct reservation_db *rw)
{
	const rocksdb_options_t *cf_opts[5];
	char **listed = NULL;
	char *err = NULL;
	size_t listed_count = 0;
	bool seen[5] = { false };
	int ret = -EIO;

	rw->opts = rocksdb_options_create();
	rw->ropts = rocksdb_readoptions_create();
	rw->wopts = rocksdb_writeoptions_create();
	if (!rw->opts || !rw->ropts || !rw->wopts)
		return -ENOMEM;
	rocksdb_options_set_create_if_missing(rw->opts, 0);
	rocksdb_options_set_create_missing_column_families(rw->opts, 0);
	rocksdb_writeoptions_set_sync(rw->wopts, 1);
	listed = rocksdb_list_column_families(rw->opts, owner->db_path,
					      &listed_count, &err);
	if (err || !listed)
		goto out;
	if (listed_count != 5) {
		ret = -EBADMSG;
		goto out;
	}
	for (size_t i = 0; i < listed_count; i++) {
		bool found = false;

		for (size_t j = 0; j < 5; j++) {
			if (!strcmp(listed[i], namespace_families[j]) &&
			    !seen[j]) {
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
		cf_opts[i] = rw->opts;
	rw->db = rocksdb_open_column_families(rw->opts, owner->db_path, 5,
					      namespace_families, cf_opts,
					      rw->handles, &err);
	if (err || !rw->db)
		goto out;
	ret = 0;
out:
	if (listed)
		rocksdb_list_column_families_destroy(listed, listed_count);
	if (err)
		rocksdb_free(err);
	return ret;
}

static int reservation_db_verify_prewrite(
	struct reservation_db *rw,
	const struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_birth_counter *counter,
	const uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN])
{
	uint8_t expected[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t binding[REFFS_V4_ROCKSDB_BINDING_LEN];
	char *err = NULL, *value = NULL;
	size_t length = 0;
	int ret;

	ret = reffs_v4_rocksdb_binding_encode(&owner->binding, binding);
	if (ret)
		return ret;
	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[4],
			       REFFS_V4_ROCKSDB_NS_KEY,
			       sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1, &length,
			       &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	if (!value || length != sizeof(binding) ||
	    memcmp(value, binding, sizeof(binding))) {
		ret = -EBADMSG;
		goto out;
	}
	rocksdb_free(value);
	value = NULL;
	ret = reffs_v4_rocksdb_birth_counter_encode(counter, expected);
	if (ret)
		return ret;
	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[4],
			       REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
			       sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
			       &length, &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	if (!value || length != sizeof(expected) ||
	    memcmp(value, expected, sizeof(expected))) {
		ret = -EBADMSG;
		goto out;
	}
	rocksdb_free(value);
	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[4],
			       (const char *)key,
			       REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN, &length,
			       &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	ret = value ? -EEXIST : 0;
out:
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	return ret;
}

static bool
request_matches(const struct reffs_v4_rocksdb_reservation_request *request,
		const struct reffs_v4_rocksdb_birth_index *record)
{
	return record->phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
	       !memcmp(record->store_id, request->store_id, 16) &&
	       !memcmp(record->sb_uuid, request->sb_uuid, 16) &&
	       !memcmp(record->birth_id, request->birth_id, 16) &&
	       record->sb_id == request->sb_id &&
	       record->inode_no == request->inode_no;
}

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (size_t i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static int
reserve_birth_locked(struct reffs_v4_rocksdb_reservation_owner *owner,
		     const struct reffs_v4_rocksdb_reservation_request *request,
		     enum reffs_v4_rocksdb_reservation_test_fault fault,
		     struct reffs_v4_rocksdb_birth_index *result)
{
	struct reffs_v4_rocksdb_birth_counter counter, observed_counter;
	struct reffs_v4_rocksdb_birth_index intended = { 0 };
	struct reservation_db rw = { 0 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t index_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	char *err = NULL;
	size_t count, observed_count;
	int ret;

	if (!owner || !request || !result ||
	    fault < REFFS_V4_ROCKSDB_RESERVE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_RESERVE_FAIL_READBACK ||
	    !nonzero_id(request->store_id) || !nonzero_id(request->sb_uuid) ||
	    !nonzero_id(request->birth_id) || !request->sb_id ||
	    !request->inode_no ||
	    memcmp(request->store_id, owner->binding.store_id, 16) ||
	    owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	for (size_t i = 0; i < count; i++) {
		if (memcmp(owner->records[i].birth_id, request->birth_id, 16))
			continue;
		if (!request_matches(request, &owner->records[i]))
			return -EEXIST;
		*result = owner->records[i];
		return 0;
	}
	if (count == owner->max_records)
		return -E2BIG;
	if (counter.high_water == UINT64_MAX)
		return -EOVERFLOW;
	memcpy(intended.store_id, request->store_id, 16);
	memcpy(intended.sb_uuid, request->sb_uuid, 16);
	memcpy(intended.birth_id, request->birth_id, 16);
	intended.sb_id = request->sb_id;
	intended.inode_no = request->inode_no;
	intended.allocation_serial = counter.high_water + 1;
	intended.phase = REFFS_V4_ROCKSDB_BIRTH_RESERVED;
	ret = reffs_v4_rocksdb_birth_index_key_encode(request->birth_id, key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_encode(&intended, index_bytes);
	if (ret)
		return ret;
	counter.high_water = intended.allocation_serial;
	ret = reffs_v4_rocksdb_birth_counter_encode(&counter, counter_bytes);
	if (ret)
		return ret;
	if (fault == REFFS_V4_ROCKSDB_RESERVE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = owner_path_check(owner);
	if (ret)
		goto poison;
	ret = reservation_db_open(owner, &rw);
	if (ret)
		goto poison;
	ret = owner_path_check(owner);
	if (ret)
		goto poison;
	/* The prewrite state is the previous counter and an absent UUID. */
	counter.high_water--;
	ret = reservation_db_verify_prewrite(&rw, owner, &counter, key);
	if (ret)
		goto poison;
	ret = owner_path_check(owner);
	if (ret)
		goto poison;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto poison;
	}
	rocksdb_writebatch_put_cf(
		batch, rw.handles[4], REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
		sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1,
		(const char *)counter_bytes, sizeof(counter_bytes));
	rocksdb_writebatch_put_cf(batch, rw.handles[4], (const char *)key,
				  sizeof(key), (const char *)index_bytes,
				  sizeof(index_bytes));
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	rocksdb_writebatch_destroy(batch);
	batch = NULL;
	reservation_db_close(&rw);
	ret = owner_path_check(owner);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_RESERVE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = owner_scan(owner, &observed_count, &observed_counter);
	if (!ret && fault == REFFS_V4_ROCKSDB_RESERVE_FAIL_READBACK)
		ret = -EIO;
	if (ret)
		goto poison;
	if (observed_counter.high_water != intended.allocation_serial ||
	    memcmp(observed_counter.store_id, intended.store_id, 16) ||
	    observed_count != count + 1) {
		ret = -EBADMSG;
		goto poison;
	}
	for (size_t i = 0; i < observed_count; i++) {
		if (memcmp(owner->records[i].birth_id, intended.birth_id, 16))
			continue;
		if (!request_matches(request, &owner->records[i]) ||
		    owner->records[i].allocation_serial !=
			    intended.allocation_serial) {
			ret = -EBADMSG;
			goto poison;
		}
		*result = owner->records[i];
		return 0;
	}
	ret = -EBADMSG;
poison:
	owner->poisoned = true;
	if (batch)
		rocksdb_writebatch_destroy(batch);
	reservation_db_close(&rw);
	if (err)
		rocksdb_free(err);
	return ret;
}

int reffs_v4_rocksdb_reserve_birth_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_reservation_request *request,
	enum reffs_v4_rocksdb_reservation_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = reserve_birth_locked(owner, request, fault, result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static const char *const sb_families[7] = {
	"default",
	"inodes",
	"dirs",
	"symlinks",
	"layouts",
	"chunks",
	REFFS_V4_ROCKSDB_SB_FAMILY,
};

struct prepare_db {
	rocksdb_t *db;
	rocksdb_options_t *opts;
	rocksdb_readoptions_t *ropts;
	rocksdb_writeoptions_t *wopts;
	rocksdb_column_family_handle_t *handles[7];
	char path[PATH_MAX];
	int sbdirfd;
	int dbdirfd;
	struct stat sb_identity;
	struct stat db_identity;
};

static void prepare_db_close(struct prepare_db *rw)
{
	for (size_t i = 0; i < 7; i++)
		if (rw->handles[i])
			rocksdb_column_family_handle_destroy(rw->handles[i]);
	if (rw->db)
		rocksdb_close(rw->db);
	if (rw->wopts)
		rocksdb_writeoptions_destroy(rw->wopts);
	if (rw->ropts)
		rocksdb_readoptions_destroy(rw->ropts);
	if (rw->opts)
		rocksdb_options_destroy(rw->opts);
	if (rw->dbdirfd >= 0)
		close(rw->dbdirfd);
	if (rw->sbdirfd >= 0)
		close(rw->sbdirfd);
	memset(rw, 0, sizeof(*rw));
	rw->sbdirfd = rw->dbdirfd = -1;
}

static int
prepare_path_check(const struct reffs_v4_rocksdb_reservation_owner *owner,
		   const struct prepare_db *rw, const char *sb_name)
{
	struct stat held_sb, path_sb, held_db, path_db;
	int ret = owner_path_check(owner);

	if (ret)
		return ret;
	if (fstat(rw->sbdirfd, &held_sb) ||
	    fstatat(owner->dirfd, sb_name, &path_sb, AT_SYMLINK_NOFOLLOW) ||
	    fstat(rw->dbdirfd, &held_db) ||
	    fstatat(rw->sbdirfd, "md.rocksdb", &path_db, AT_SYMLINK_NOFOLLOW))
		return -ESTALE;
	if (!same_file(&rw->sb_identity, &held_sb) ||
	    !same_file(&rw->sb_identity, &path_sb) ||
	    !same_file(&rw->db_identity, &held_db) ||
	    !same_file(&rw->db_identity, &path_db))
		return -ESTALE;
	return 0;
}

static int owner_pin_sb(struct reffs_v4_rocksdb_reservation_owner *owner,
			uint64_t sb_id)
{
	char sb_name[32];
	struct stat path_sb, held_sb;
	int n, fd, ret;

	n = snprintf(sb_name, sizeof(sb_name), "sb_%" PRIu64, sb_id);
	if (n < 0 || (size_t)n >= sizeof(sb_name))
		return -ENAMETOOLONG;
	ret = owner_path_check(owner);
	if (ret)
		return ret;
	if (owner->sbdirfd >= 0) {
		if (owner->pinned_sb_id != sb_id ||
		    fstat(owner->sbdirfd, &held_sb) ||
		    fstatat(owner->dirfd, sb_name, &path_sb,
			    AT_SYMLINK_NOFOLLOW) ||
		    !same_file(&owner->pinned_sb_identity, &held_sb) ||
		    !same_file(&owner->pinned_sb_identity, &path_sb))
			return -ESTALE;
		return 0;
	}
	fd = openat(owner->dirfd, sb_name,
		    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &held_sb) ||
	    fstatat(owner->dirfd, sb_name, &path_sb, AT_SYMLINK_NOFOLLOW) ||
	    !same_file(&held_sb, &path_sb)) {
		close(fd);
		return -ESTALE;
	}
	if (held_sb.st_uid != geteuid() || (held_sb.st_mode & 077)) {
		close(fd);
		return -EACCES;
	}
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
		close(fd);
		return ret;
	}
	owner->sbdirfd = fd;
	owner->pinned_sb_id = sb_id;
	owner->pinned_sb_identity = held_sb;
	return 0;
}

static int
prepare_db_open(const struct reffs_v4_rocksdb_reservation_owner *owner,
		uint64_t sb_id, bool readonly, struct prepare_db *rw,
		char sb_name[32])
{
	const rocksdb_options_t *cf_opts[7];
	char **listed = NULL, *err = NULL;
	bool seen[7] = { false };
	size_t listed_count = 0;
	int n, ret = -EIO;

	rw->sbdirfd = rw->dbdirfd = -1;
	n = snprintf(sb_name, 32, "sb_%" PRIu64, sb_id);
	if (n < 0 || n >= 32)
		return -ENAMETOOLONG;
	if (owner->sbdirfd < 0 || owner->pinned_sb_id != sb_id)
		return -EINVAL;
	rw->sbdirfd = fcntl(owner->sbdirfd, F_DUPFD_CLOEXEC, 0);
	if (rw->sbdirfd < 0)
		return -errno;
	if (fstat(rw->sbdirfd, &rw->sb_identity))
		return -errno;
	rw->dbdirfd = openat(rw->sbdirfd, "md.rocksdb",
			     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (rw->dbdirfd < 0)
		return -errno;
	if (fstat(rw->dbdirfd, &rw->db_identity))
		return -errno;
	n = snprintf(rw->path, sizeof(rw->path), "%s/%s/md.rocksdb",
		     owner->state_dir, sb_name);
	if (n < 0 || (size_t)n >= sizeof(rw->path))
		return -ENAMETOOLONG;
	ret = prepare_path_check(owner, rw, sb_name);
	if (ret)
		return ret;
	rw->opts = rocksdb_options_create();
	rw->ropts = rocksdb_readoptions_create();
	if (!readonly)
		rw->wopts = rocksdb_writeoptions_create();
	if (!rw->opts || !rw->ropts || (!readonly && !rw->wopts))
		return -ENOMEM;
	rocksdb_options_set_create_if_missing(rw->opts, 0);
	rocksdb_options_set_create_missing_column_families(rw->opts, 0);
	if (rw->wopts)
		rocksdb_writeoptions_set_sync(rw->wopts, 1);
	listed = rocksdb_list_column_families(rw->opts, rw->path, &listed_count,
					      &err);
	if (err || !listed)
		goto out;
	if (listed_count != 7) {
		ret = -EBADMSG;
		goto out;
	}
	for (size_t i = 0; i < listed_count; i++) {
		bool found = false;

		for (size_t j = 0; j < 7; j++) {
			if (!strcmp(listed[i], sb_families[j]) && !seen[j]) {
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
	for (size_t i = 0; i < 7; i++)
		cf_opts[i] = rw->opts;
	if (readonly)
		rw->db = rocksdb_open_for_read_only_column_families(
			rw->opts, rw->path, 7, sb_families, cf_opts,
			rw->handles, 0, &err);
	else
		rw->db = rocksdb_open_column_families(rw->opts, rw->path, 7,
						      sb_families, cf_opts,
						      rw->handles, &err);
	if (err || !rw->db)
		goto out;
	ret = prepare_path_check(owner, rw, sb_name);
out:
	if (listed)
		rocksdb_list_column_families_destroy(listed, listed_count);
	if (err)
		rocksdb_free(err);
	return ret;
}

static int prepare_get(struct prepare_db *rw, size_t family, const void *key,
		       size_t key_len, const uint8_t *expected,
		       size_t expected_len, bool absent)
{
	char *err = NULL, *value;
	size_t length = 0;
	int ret;

	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[family], key,
			       key_len, &length, &err);
	if (err)
		ret = -EIO;
	else if (absent)
		ret = value ? -EEXIST : 0;
	else
		ret = value && length == expected_len &&
				      !memcmp(value, expected, expected_len) ?
			      0 :
			      -EBADMSG;
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	return ret;
}

static int prepare_no_prior_edge(struct prepare_db *rw)
{
	static const char prefix[] = "v4edge:";
	rocksdb_iterator_t *it;
	char *err = NULL;
	size_t key_len;
	const char *key;
	int ret = 0;

	it = rocksdb_create_iterator_cf(rw->db, rw->ropts, rw->handles[6]);
	if (!it)
		return -ENOMEM;
	rocksdb_iter_seek(it, prefix, sizeof(prefix) - 1);
	if (rocksdb_iter_valid(it)) {
		key = rocksdb_iter_key(it, &key_len);
		if (key_len >= sizeof(prefix) - 1 &&
		    !memcmp(key, prefix, sizeof(prefix) - 1))
			ret = -EEXIST;
	}
	rocksdb_iter_get_error(it, &err);
	if (err) {
		rocksdb_free(err);
		ret = -EIO;
	}
	rocksdb_iter_destroy(it);
	return ret;
}

static int
prepare_parent_read(struct prepare_db *rw,
		    const struct reffs_v4_rocksdb_binding *ns,
		    const struct reffs_v4_rocksdb_sb_binding *sb,
		    const struct reffs_v4_rocksdb_birth_index *parent)
{
	uint8_t key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
	struct reffs_v4_rocksdb_birth birth;
	struct reffs_v4_rocksdb_root_inode root;
	char *err = NULL, *value = NULL;
	size_t length = 0;
	int ret;

	ret = reffs_v4_rocksdb_birth_key_encode(parent->inode_no, key);
	if (ret)
		return ret;
	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[6],
			       (const char *)key, sizeof(key), &length, &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	if (!value || length != REFFS_V4_ROCKSDB_BIRTH_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_birth_decode((uint8_t *)value, length, &birth);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_birth_join(ns, sb, parent->sb_id,
					  parent->sb_uuid, parent->inode_no,
					  parent->birth_id, &birth);
	if (ret || birth.phase != REFFS_V4_ROCKSDB_BIRTH_ENABLED) {
		ret = -EBADMSG;
		goto out;
	}
	rocksdb_key_ino(inode_key, parent->inode_no);
	rocksdb_free(value);
	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[1],
			       (const char *)inode_key, sizeof(inode_key),
			       &length, &err);
	if (err) {
		ret = -EIO;
		goto out;
	}
	if (!value || length != REFFS_V4_ROCKSDB_ROOT_INODE_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_decode((const uint8_t *)value, length,
						 &root);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_join(ns, sb, parent, &root);
	if (ret || root.revision != birth.revision)
		ret = -EBADMSG;
out:
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	return ret;
}

static bool index_equal(const struct reffs_v4_rocksdb_birth_index *a,
			const struct reffs_v4_rocksdb_birth_index *b)
{
	return !memcmp(a->store_id, b->store_id, 16) &&
	       !memcmp(a->sb_uuid, b->sb_uuid, 16) &&
	       !memcmp(a->birth_id, b->birth_id, 16) && a->sb_id == b->sb_id &&
	       a->inode_no == b->inode_no &&
	       a->allocation_serial == b->allocation_serial &&
	       a->phase == b->phase;
}

static int
prepare_index_check(const struct reffs_v4_rocksdb_reservation_owner *owner,
		    size_t count,
		    const struct reffs_v4_rocksdb_birth_index *parent,
		    const struct reffs_v4_rocksdb_birth_index *child)
{
	bool found_parent = false, found_child = false;

	for (size_t i = 0; i < count; i++) {
		const struct reffs_v4_rocksdb_birth_index *record =
			&owner->records[i];

		if (!memcmp(record->birth_id, parent->birth_id, 16)) {
			if (found_parent || !index_equal(record, parent))
				return -EBADMSG;
			found_parent = true;
		}
		if (!memcmp(record->birth_id, child->birth_id, 16)) {
			if (found_child || !index_equal(record, child))
				return -EBADMSG;
			found_child = true;
		}
	}
	return found_parent && found_child ? 0 : -EBADMSG;
}

static int prepare_index_with_extra_check(
	const struct reffs_v4_rocksdb_reservation_owner *owner, size_t count,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_birth_index *extra)
{
	bool found = false;

	if (!extra)
		return count == 2 ? prepare_index_check(owner, count, parent,
							child) :
				    -EBADMSG;
	if (count != 3 || extra->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    !memcmp(extra->birth_id, parent->birth_id, 16) ||
	    !memcmp(extra->birth_id, child->birth_id, 16) ||
	    extra->inode_no == parent->inode_no ||
	    extra->inode_no == child->inode_no ||
	    prepare_index_check(owner, count, parent, child))
		return -EBADMSG;
	for (size_t i = 0; i < count; i++) {
		if (memcmp(owner->records[i].birth_id, extra->birth_id, 16))
			continue;
		if (found || !index_equal(&owner->records[i], extra))
			return -EBADMSG;
		found = true;
	}
	return found ? 0 : -EBADMSG;
}

static int
prepare_child_locked(struct reffs_v4_rocksdb_reservation_owner *owner,
		     const struct reffs_v4_rocksdb_sb_binding *sb,
		     const struct reffs_v4_rocksdb_birth_index *parent,
		     const struct reffs_v4_rocksdb_birth_index *child,
		     const struct reffs_v4_inode_record *inode,
		     const struct reffs_v4_rocksdb_edge *edge,
		     enum reffs_v4_rocksdb_prepare_test_fault fault,
		     struct reffs_v4_rocksdb_birth *result)
{
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
	char sb_name[32], *err = NULL;
	size_t count, observed_count, inode_len = 0, edge_len = 0;
	uint64_t expected_high_water;
	int ret;

	if (!owner || !sb || !parent || !child || !inode || !edge || !result ||
	    fault < REFFS_V4_ROCKSDB_PREPARE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_PREPARE_FAIL_READBACK ||
	    owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    parent->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING ||
	    memcmp(parent->birth_id, sb->selected_root_id, 16) ||
	    parent->sb_id != child->sb_id ||
	    memcmp(parent->sb_uuid, child->sb_uuid, 16) ||
	    !memcmp(parent->birth_id, child->birth_id, 16) ||
	    parent->inode_no == child->inode_no ||
	    inode->phase != REFFS_V4_INODE_PREPARING ||
	    inode->metadata.parent_ino != parent->inode_no ||
	    memcmp(inode->store_id, child->store_id, 16) ||
	    memcmp(inode->super_id, child->sb_uuid, 16) ||
	    memcmp(inode->file_id, child->birth_id, 16) ||
	    inode->inode_no != child->inode_no)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	ret = reffs_v4_rocksdb_sb_binding_join(&owner->binding, sb,
					       child->sb_id, child->sb_uuid);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_key_encode(parent->birth_id, edge->cookie,
					       edge_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_identity_join(
		&owner->binding, sb, child->sb_id, child->sb_uuid,
		parent->inode_no, parent->birth_id, child, edge_key,
		sizeof(edge_key), edge);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(inode, inode_bytes, sizeof(inode_bytes),
				    &inode_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_encode(edge, edge_bytes, sizeof(edge_bytes),
					   &edge_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	memcpy(birth.store_id, child->store_id, 16);
	memcpy(birth.sb_uuid, child->sb_uuid, 16);
	memcpy(birth.birth_id, child->birth_id, 16);
	birth.sb_id = child->sb_id;
	birth.inode_no = child->inode_no;
	birth.revision = inode->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_encode(&birth, birth_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(child->inode_no, birth_key);
	if (ret)
		return ret;
	rocksdb_key_ino(inode_key, child->inode_no);
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	expected_high_water = counter.high_water;
	ret = prepare_index_check(owner, count, parent, child);
	if (ret)
		goto poison;
	ret = owner_pin_sb(owner, child->sb_id);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_PREPARE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = prepare_db_open(owner, child->sb_id, false, &rw, sb_name);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, REFFS_V4_ROCKSDB_SB_KEY,
			  sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			  sizeof(sb_bytes), false);
	if (ret)
		goto poison;
	ret = prepare_parent_read(&rw, &owner->binding, sb, parent);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 1, inode_key, sizeof(inode_key), NULL, 0, true);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, birth_key, sizeof(birth_key), NULL, 0, true);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, edge_key, sizeof(edge_key), NULL, 0, true);
	if (ret)
		goto poison;
	ret = prepare_no_prior_edge(&rw);
	if (ret)
		goto poison;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto poison;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[1], (const char *)inode_key,
				  sizeof(inode_key), (const char *)inode_bytes,
				  inode_len);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)birth_key,
				  sizeof(birth_key), (const char *)birth_bytes,
				  sizeof(birth_bytes));
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)edge_key,
				  sizeof(edge_key), (const char *)edge_bytes,
				  edge_len);
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	rocksdb_writebatch_destroy(batch);
	batch = NULL;
	prepare_db_close(&rw);
	if (fault == REFFS_V4_ROCKSDB_PREPARE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = owner_scan(owner, &observed_count, &counter);
	if (ret)
		goto poison;
	ret = observed_count == count &&
			      counter.high_water == expected_high_water ?
		      prepare_index_check(owner, observed_count, parent,
					  child) :
		      -EBADMSG;
	if (ret)
		goto poison;
	ret = prepare_db_open(owner, child->sb_id, true, &rw, sb_name);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, REFFS_V4_ROCKSDB_SB_KEY,
			  sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			  sizeof(sb_bytes), false);
	if (ret)
		goto poison;
	ret = prepare_parent_read(&rw, &owner->binding, sb, parent);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 1, inode_key, sizeof(inode_key), inode_bytes,
			  inode_len, false);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, birth_key, sizeof(birth_key), birth_bytes,
			  sizeof(birth_bytes), false);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, edge_key, sizeof(edge_key), edge_bytes,
			  edge_len, false);
	if (ret)
		goto poison;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_PREPARE_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	prepare_db_close(&rw);
	*result = birth;
	return 0;
poison:
	owner->poisoned = true;
	if (batch)
		rocksdb_writebatch_destroy(batch);
	prepare_db_close(&rw);
	if (err)
		rocksdb_free(err);
	return ret;
}

int reffs_v4_rocksdb_prepare_child_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *expected_child,
	const struct reffs_v4_inode_record *child_inode,
	const struct reffs_v4_rocksdb_edge *edge,
	enum reffs_v4_rocksdb_prepare_test_fault fault,
	struct reffs_v4_rocksdb_birth *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = prepare_child_locked(owner, expected_sb, expected_parent,
				   expected_child, child_inode, edge, fault,
				   result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

struct inventory_item {
	const uint8_t *key;
	size_t key_len;
	uint8_t *value;
	size_t capacity;
	size_t value_len;
};

static int inventory_key_compare(const struct inventory_item *a,
				 const struct inventory_item *b)
{
	size_t common = a->key_len < b->key_len ? a->key_len : b->key_len;
	int cmp = memcmp(a->key, b->key, common);

	return cmp ? cmp :
		     (a->key_len > b->key_len) - (a->key_len < b->key_len);
}

static int inventory_exact_family(struct prepare_db *rw, size_t family,
				  struct inventory_item *items, size_t count)
{
	struct inventory_item *order[2 + 2 * REFFS_V4_ROCKSDB_EDGE_SET_MAX];
	rocksdb_iterator_t *it;
	char *err = NULL;
	int ret = 0;

	if (count > sizeof(order) / sizeof(order[0]))
		return -E2BIG;
	for (size_t i = 0; i < count; i++)
		order[i] = &items[i];
	for (size_t i = 1; i < count; i++) {
		struct inventory_item *item = order[i];
		size_t j = i;

		while (j && inventory_key_compare(item, order[j - 1]) < 0) {
			order[j] = order[j - 1];
			j--;
		}
		order[j] = item;
	}
	it = rocksdb_create_iterator_cf(rw->db, rw->ropts, rw->handles[family]);
	if (!it)
		return -ENOMEM;
	rocksdb_iter_seek_to_first(it);
	for (size_t i = 0; i < count; i++) {
		const char *key, *value;
		size_t key_len, value_len;

		if (!rocksdb_iter_valid(it)) {
			ret = -EBADMSG;
			break;
		}
		key = rocksdb_iter_key(it, &key_len);
		value = rocksdb_iter_value(it, &value_len);
		if (key_len != order[i]->key_len ||
		    memcmp(key, order[i]->key, key_len) || !value_len ||
		    value_len > order[i]->capacity) {
			ret = -EBADMSG;
			break;
		}
		memcpy(order[i]->value, value, value_len);
		order[i]->value_len = value_len;
		rocksdb_iter_next(it);
	}
	if (!ret && rocksdb_iter_valid(it))
		ret = -EBADMSG;
	rocksdb_iter_get_error(it, &err);
	if (err) {
		rocksdb_free(err);
		ret = -EIO;
	}
	rocksdb_iter_destroy(it);
	return ret;
}

static int inventory_child_with_extra_locked(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_edge *expected_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_child_inventory_state state, bool directory_child,
	const struct reffs_v4_rocksdb_birth_index *reserved_extra, void *result)
{
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth parent_birth, child_birth;
	struct reffs_v4_inode_record inode;
	struct reffs_v4_rocksdb_directory_inode directory;
	struct reffs_v4_rocksdb_edge edge;
	struct reffs_v4_rocksdb_root_inode root;
	struct reffs_v4_rocksdb_root_inode_v2 root_v2;
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	const rocksdb_snapshot_t *snapshot = NULL;
	uint8_t root_inode_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t child_inode_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t root_birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t child_birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t root_inode_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t child_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t root_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t child_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t observed_sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t expected_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	struct inventory_item inodes[2], sidecars[4];
	char sb_name[32];
	size_t count, observed_count, expected_edge_len = 0;
	uint64_t high_water, root_revision;
	int ret;

	if (!owner || !sb || !parent || !child || !expected_edge ||
	    !expected_root_inode ||
	    (expected_root_inode_len != REFFS_V4_ROCKSDB_ROOT_INODE_LEN &&
	     (!directory_child ||
	      expected_root_inode_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	      expected_root_inode_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN)) ||
	    !result || state < REFFS_V4_ROCKSDB_CHILD_PREPARED ||
	    state > REFFS_V4_ROCKSDB_CHILD_PUBLISHED ||
	    parent->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != (state == REFFS_V4_ROCKSDB_CHILD_PUBLISHED ?
				     REFFS_V4_ROCKSDB_BIRTH_PUBLISHED :
				     REFFS_V4_ROCKSDB_BIRTH_RESERVED) ||
	    expected_edge->phase != (state == REFFS_V4_ROCKSDB_CHILD_PREPARED ?
					     REFFS_V4_ROCKSDB_EDGE_PREPARING :
					     REFFS_V4_ROCKSDB_EDGE_ENABLED) ||
	    parent->sb_id != child->sb_id ||
	    memcmp(parent->sb_uuid, child->sb_uuid, 16) ||
	    memcmp(parent->birth_id, sb->selected_root_id, 16) ||
	    !memcmp(parent->birth_id, child->birth_id, 16) ||
	    parent->inode_no == child->inode_no)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	ret = reffs_v4_rocksdb_sb_binding_join(&owner->binding, sb,
					       child->sb_id, child->sb_uuid);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_key_encode(parent->birth_id,
					       expected_edge->cookie, edge_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_identity_join(
		&owner->binding, sb, child->sb_id, child->sb_uuid,
		parent->inode_no, parent->birth_id, child, edge_key,
		sizeof(edge_key), expected_edge);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_encode(expected_edge, expected_edge_bytes,
					   sizeof(expected_edge_bytes),
					   &expected_edge_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(parent->inode_no,
						root_birth_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(child->inode_no,
						child_birth_key);
	if (ret)
		return ret;
	rocksdb_key_ino(root_inode_key, parent->inode_no);
	rocksdb_key_ino(child_inode_key, child->inode_no);
	inodes[0] = (struct inventory_item){
		root_inode_key,
		sizeof(root_inode_key),
		root_inode_bytes,
		sizeof(root_inode_bytes),
		0,
	};
	inodes[1] = (struct inventory_item){
		child_inode_key,
		sizeof(child_inode_key),
		child_inode_bytes,
		sizeof(child_inode_bytes),
		0,
	};
	sidecars[0] = (struct inventory_item){
		(const uint8_t *)REFFS_V4_ROCKSDB_SB_KEY,
		sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1,
		observed_sb_bytes,
		sizeof(observed_sb_bytes),
		0,
	};
	sidecars[1] = (struct inventory_item){
		root_birth_key,
		sizeof(root_birth_key),
		root_birth_bytes,
		sizeof(root_birth_bytes),
		0,
	};
	sidecars[2] = (struct inventory_item){
		child_birth_key,
		sizeof(child_birth_key),
		child_birth_bytes,
		sizeof(child_birth_bytes),
		0,
	};
	sidecars[3] = (struct inventory_item){
		edge_key, sizeof(edge_key), edge_bytes, sizeof(edge_bytes), 0,
	};
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto out;
	high_water = counter.high_water;
	if ((reserved_extra &&
	     counter.high_water != reserved_extra->allocation_serial) ||
	    prepare_index_with_extra_check(owner, count, parent, child,
					   reserved_extra)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = owner_pin_sb(owner, child->sb_id);
	if (ret)
		goto out;
	ret = prepare_db_open(owner, child->sb_id, true, &rw, sb_name);
	if (ret)
		goto out;
	snapshot = rocksdb_create_snapshot(rw.db);
	if (!snapshot) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_readoptions_set_snapshot(rw.ropts, snapshot);
	for (size_t family = 0; family < 7; family++) {
		struct inventory_item *items = NULL;
		size_t nitems = 0;

		if (family == 1) {
			items = inodes;
			nitems = 2;
		} else if (family == 6) {
			items = sidecars;
			nitems = 4;
		}
		ret = inventory_exact_family(&rw, family, items, nitems);
		if (ret)
			goto out;
	}
	ret = sidecars[0].value_len == sizeof(sb_bytes) &&
			      sidecars[1].value_len ==
				      sizeof(root_birth_bytes) &&
			      sidecars[2].value_len ==
				      sizeof(child_birth_bytes) &&
			      inodes[0].value_len == expected_root_inode_len &&
			      !memcmp(root_inode_bytes, expected_root_inode,
				      expected_root_inode_len) &&
			      !memcmp(sidecars[0].value, sb_bytes,
				      sizeof(sb_bytes)) ?
		      0 :
		      -EBADMSG;
	if (ret)
		goto out;
	if (expected_root_inode_len == REFFS_V4_ROCKSDB_ROOT_INODE_LEN) {
		ret = reffs_v4_rocksdb_root_inode_decode(
			root_inode_bytes, inodes[0].value_len, &root);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_root_inode_join(&owner->binding, sb,
						       parent, &root);
		root_revision = root.revision;
	} else {
		ret = reffs_v4_rocksdb_root_inode_v2_decode(
			root_inode_bytes, inodes[0].value_len, &root_v2);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb,
							  parent, &root_v2);
		root_revision = root_v2.inode.revision;
	}
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_birth_decode(
		root_birth_bytes, sizeof(root_birth_bytes), &parent_birth);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_birth_join(&owner->binding, sb, parent->sb_id,
					  parent->sb_uuid, parent->inode_no,
					  parent->birth_id, &parent_birth);
	if (ret || parent_birth.phase != REFFS_V4_ROCKSDB_BIRTH_ENABLED ||
	    parent_birth.revision != root_revision) {
		ret = -EBADMSG;
		goto out;
	}
	if (directory_child) {
		ret = reffs_v4_rocksdb_directory_inode_decode(
			child_inode_bytes, inodes[1].value_len, &directory);
		if (ret)
			goto out;
		if (directory.phase !=
			    (state == REFFS_V4_ROCKSDB_CHILD_PREPARED ?
				     REFFS_V4_ROCKSDB_DIR_PREPARING :
				     REFFS_V4_ROCKSDB_DIR_ENABLED) ||
		    directory.metadata.parent_ino != parent->inode_no) {
			ret = -EBADMSG;
			goto out;
		}
	} else {
		ret = reffs_v4_inode_decode(child_inode_bytes,
					    inodes[1].value_len, &inode);
		if (ret)
			goto out;
		if (inode.phase != (state == REFFS_V4_ROCKSDB_CHILD_PREPARED ?
					    REFFS_V4_INODE_PREPARING :
					    REFFS_V4_INODE_ENABLED) ||
		    inode.metadata.parent_ino != parent->inode_no) {
			ret = -EBADMSG;
			goto out;
		}
	}
	ret = reffs_v4_rocksdb_birth_decode(
		child_birth_bytes, sizeof(child_birth_bytes), &child_birth);
	if (ret)
		goto out;
	ret = directory_child ?
		      reffs_v4_rocksdb_birth_join(
			      &owner->binding, sb, child->sb_id, child->sb_uuid,
			      child->inode_no, child->birth_id, &child_birth) :
		      reffs_v4_rocksdb_birth_regular_file_join(
			      &owner->binding, sb, child->sb_id, child->sb_uuid,
			      child->inode_no, child->birth_id, &child_birth,
			      &inode);
	if (ret ||
	    child_birth.phase != (state == REFFS_V4_ROCKSDB_CHILD_PREPARED ?
					  REFFS_V4_ROCKSDB_BIRTH_PREPARING :
					  REFFS_V4_ROCKSDB_BIRTH_ENABLED) ||
	    child_birth.revision !=
		    (directory_child ? directory.revision : inode.revision)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_edge_decode(edge_bytes, sidecars[3].value_len,
					   &edge);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_edge_identity_join(
		&owner->binding, sb, child->sb_id, child->sb_uuid,
		parent->inode_no, parent->birth_id, child, edge_key,
		sizeof(edge_key), &edge);
	if (ret || sidecars[3].value_len != expected_edge_len ||
	    memcmp(edge_bytes, expected_edge_bytes, expected_edge_len)) {
		ret = -EBADMSG;
		goto out;
	}
	if (directory_child) {
		ret = reffs_v4_rocksdb_directory_inode_join(&owner->binding, sb,
							    parent, child,
							    edge_key, &edge,
							    &directory);
		if (ret)
			goto out;
	}
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto out;
	rocksdb_release_snapshot(rw.db, snapshot);
	snapshot = NULL;
	prepare_db_close(&rw);
	ret = owner_scan(owner, &observed_count, &counter);
	if (ret)
		goto out;
	if (observed_count != count || counter.high_water != high_water ||
	    prepare_index_with_extra_check(owner, observed_count, parent, child,
					   reserved_extra)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = owner_pin_sb(owner, child->sb_id);
	if (ret)
		goto out;
	if (directory_child)
		*(struct reffs_v4_rocksdb_directory_inode *)result = directory;
	else
		*(struct reffs_v4_inode_record *)result = inode;
	return 0;
out:
	owner->poisoned = true;
	if (snapshot)
		rocksdb_release_snapshot(rw.db, snapshot);
	prepare_db_close(&rw);
	return ret;
}

static int
inventory_child_locked(struct reffs_v4_rocksdb_reservation_owner *owner,
		       const struct reffs_v4_rocksdb_sb_binding *sb,
		       const struct reffs_v4_rocksdb_birth_index *parent,
		       const struct reffs_v4_rocksdb_birth_index *child,
		       const struct reffs_v4_rocksdb_edge *expected_edge,
		       const uint8_t *expected_root_inode,
		       size_t expected_root_inode_len,
		       enum reffs_v4_rocksdb_child_inventory_state state,
		       bool directory_child, void *result)
{
	return inventory_child_with_extra_locked(
		owner, sb, parent, child, expected_edge, expected_root_inode,
		expected_root_inode_len, state, directory_child, NULL, result);
}

int reffs_v4_rocksdb_one_child_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *expected_child,
	const struct reffs_v4_rocksdb_edge *expected_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_child_inventory_state state,
	struct reffs_v4_inode_record *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = inventory_child_locked(owner, expected_sb, expected_parent,
				     expected_child, expected_edge,
				     expected_root_inode,
				     expected_root_inode_len, state, false,
				     result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_classify_child_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_birth_index *reserved_child,
	const struct reffs_v4_rocksdb_edge *preparing_edge,
	const uint8_t *root_bytes, size_t root_len,
	enum reffs_v4_rocksdb_child_inventory_state *state,
	struct reffs_v4_inode_record *inode)
{
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth_index observed_child;
	struct reffs_v4_rocksdb_edge observed_edge, expected_edge;
	struct reffs_v4_inode_record observed_inode;
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	enum reffs_v4_rocksdb_child_inventory_state observed_state;
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	char sb_name[32], *err = NULL, *value = NULL;
	size_t count, length = 0;
	int ret;

	if (!owner || !sb || !parent || !reserved_child || !preparing_edge ||
	    !root_bytes || !state || !inode ||
	    reserved_child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    preparing_edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 2) {
		ret = -EBADMSG;
		goto poison;
	}
	observed_child = *reserved_child;
	for (size_t i = 0; i < count; i++) {
		if (!memcmp(owner->records[i].birth_id,
			    reserved_child->birth_id, 16)) {
			observed_child.phase = owner->records[i].phase;
			break;
		}
	}
	if ((observed_child.phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
	     observed_child.phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED) ||
	    prepare_index_check(owner, count, parent, &observed_child)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_pin_sb(owner, reserved_child->sb_id);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_edge_key_encode(
		parent->birth_id, preparing_edge->cookie, edge_key);
	if (ret)
		goto poison;
	ret = prepare_db_open(owner, reserved_child->sb_id, true, &rw, sb_name);
	if (ret)
		goto poison;
	value = rocksdb_get_cf(rw.db, rw.ropts, rw.handles[6],
			       (const char *)edge_key, sizeof(edge_key),
			       &length, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	if (!value || length > REFFS_V4_ROCKSDB_EDGE_MAX_LEN) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_rocksdb_edge_decode((const uint8_t *)value, length,
					   &observed_edge);
	if (ret)
		goto poison;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	rocksdb_free(value);
	value = NULL;
	prepare_db_close(&rw);
	if (observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
	    observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_PREPARING)
		observed_state = REFFS_V4_ROCKSDB_CHILD_PREPARED;
	else if (observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)
		observed_state = REFFS_V4_ROCKSDB_CHILD_SB_ENABLED;
	else if (observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_PUBLISHED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)
		observed_state = REFFS_V4_ROCKSDB_CHILD_PUBLISHED;
	else {
		ret = -EBADMSG;
		goto poison;
	}
	expected_edge = *preparing_edge;
	expected_edge.phase = observed_edge.phase;
	ret = inventory_child_locked(owner, sb, parent, &observed_child,
				     &expected_edge, root_bytes, root_len,
				     observed_state, false, &observed_inode);
	if (ret)
		goto poison;
	*state = observed_state;
	*inode = observed_inode;
	goto out;
poison:
	owner->poisoned = true;
out:
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	prepare_db_close(&rw);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int sibling_index_check(
	const struct reffs_v4_rocksdb_reservation_owner *owner, size_t count,
	const struct reffs_v4_rocksdb_birth_index *parent,
	const struct reffs_v4_rocksdb_edge_member *members, size_t member_count)
{
	bool seen[1 + REFFS_V4_ROCKSDB_EDGE_SET_MAX] = { false };

	if (member_count > REFFS_V4_ROCKSDB_EDGE_SET_MAX ||
	    count != member_count + 1)
		return -EBADMSG;
	for (size_t i = 0; i < count; i++) {
		bool matched = false;

		for (size_t j = 0; j < count; j++) {
			const struct reffs_v4_rocksdb_birth_index *expected =
				j ? &members[j - 1].child : parent;

			if (!index_equal(&owner->records[i], expected))
				continue;
			if (seen[j] || matched)
				return -EBADMSG;
			seen[j] = matched = true;
		}
		if (!matched)
			return -EBADMSG;
	}
	for (size_t i = 0; i < count; i++)
		if (!seen[i])
			return -EBADMSG;
	return 0;
}

struct sibling_inventory_buffers {
	uint8_t inode_keys[1 + REFFS_V4_ROCKSDB_EDGE_SET_MAX]
			  [ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_keys[1 + REFFS_V4_ROCKSDB_EDGE_SET_MAX]
			  [REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t inode_bytes[REFFS_V4_ROCKSDB_EDGE_SET_MAX]
			   [REFFS_V4_INODE_MAX_LEN];
	uint8_t birth_bytes[1 + REFFS_V4_ROCKSDB_EDGE_SET_MAX]
			   [REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_SET_MAX]
			  [REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t expected_edges[REFFS_V4_ROCKSDB_EDGE_SET_MAX]
			      [REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_INODE_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t observed_sb[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	struct inventory_item inodes[1 + REFFS_V4_ROCKSDB_EDGE_SET_MAX];
	struct inventory_item sidecars[2 + 2 * REFFS_V4_ROCKSDB_EDGE_SET_MAX];
	struct reffs_v4_inode_record staged[REFFS_V4_ROCKSDB_EDGE_SET_MAX];
	size_t edge_lens[REFFS_V4_ROCKSDB_EDGE_SET_MAX];
};

static int
sibling_inventory_locked(struct reffs_v4_rocksdb_reservation_owner *owner,
			 const struct reffs_v4_rocksdb_sb_binding *sb,
			 const struct reffs_v4_rocksdb_birth_index *parent,
			 const struct reffs_v4_rocksdb_edge_member *members,
			 size_t member_count,
			 const uint8_t *expected_root_inode, size_t root_len,
			 struct reffs_v4_inode_record *result)
{
	struct sibling_inventory_buffers *b = NULL;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth root_birth, child_birth;
	struct reffs_v4_rocksdb_root_inode root;
	struct reffs_v4_rocksdb_edge edge;
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	const rocksdb_snapshot_t *snapshot = NULL;
	size_t count, observed_count, validated = 0;
	uint64_t high_water;
	char sb_name[32];
	int ret;

	if (!owner || !sb || !parent || !members || !expected_root_inode ||
	    !member_count || member_count > REFFS_V4_ROCKSDB_EDGE_SET_MAX ||
	    root_len != REFFS_V4_ROCKSDB_ROOT_INODE_LEN || !result ||
	    owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	b = calloc(1, sizeof(*b));
	if (!b)
		return -ENOMEM;
	ret = reffs_v4_rocksdb_edge_set_join(&owner->binding, sb, parent,
					     members, member_count, &validated);
	if (ret)
		goto free_only;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, b->sb_bytes);
	if (ret)
		goto free_only;
	for (size_t i = 0; i <= member_count; i++) {
		uint64_t inode_no = i ? members[i - 1].child.inode_no :
					parent->inode_no;

		rocksdb_key_ino(b->inode_keys[i], inode_no);
		ret = reffs_v4_rocksdb_birth_key_encode(inode_no,
							b->birth_keys[i]);
		if (ret)
			goto free_only;
	}
	b->inodes[0] = (struct inventory_item){
		b->inode_keys[0],
		sizeof(b->inode_keys[0]),
		b->root_bytes,
		sizeof(b->root_bytes),
		0,
	};
	b->sidecars[0] = (struct inventory_item){
		(const uint8_t *)REFFS_V4_ROCKSDB_SB_KEY,
		sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1,
		b->observed_sb,
		sizeof(b->observed_sb),
		0,
	};
	for (size_t i = 0; i <= member_count; i++) {
		b->sidecars[i + 1] = (struct inventory_item){
			b->birth_keys[i],
			sizeof(b->birth_keys[i]),
			b->birth_bytes[i],
			sizeof(b->birth_bytes[i]),
			0,
		};
		if (!i)
			continue;
		b->inodes[i] = (struct inventory_item){
			b->inode_keys[i],
			sizeof(b->inode_keys[i]),
			b->inode_bytes[i - 1],
			sizeof(b->inode_bytes[i - 1]),
			0,
		};
	}
	for (size_t i = 0; i < member_count; i++) {
		ret = reffs_v4_rocksdb_edge_encode(&members[i].edge,
						   b->expected_edges[i],
						   sizeof(b->expected_edges[i]),
						   &b->edge_lens[i]);
		if (ret)
			goto free_only;
		b->sidecars[member_count + 2 + i] = (struct inventory_item){
			members[i].key,
			sizeof(members[i].key),
			b->edge_bytes[i],
			sizeof(b->edge_bytes[i]),
			0,
		};
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto out;
	high_water = counter.high_water;
	ret = sibling_index_check(owner, count, parent, members, member_count);
	if (ret)
		goto out;
	ret = owner_pin_sb(owner, parent->sb_id);
	if (ret)
		goto out;
	ret = prepare_db_open(owner, parent->sb_id, true, &rw, sb_name);
	if (ret)
		goto out;
	snapshot = rocksdb_create_snapshot(rw.db);
	if (!snapshot) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_readoptions_set_snapshot(rw.ropts, snapshot);
	for (size_t family = 0; family < 7; family++) {
		struct inventory_item *items = NULL;
		size_t nitems = 0;

		if (family == 1) {
			items = b->inodes;
			nitems = member_count + 1;
		} else if (family == 6) {
			items = b->sidecars;
			nitems = 2 + 2 * member_count;
		}
		ret = inventory_exact_family(&rw, family, items, nitems);
		if (ret)
			goto out;
	}
	if (b->sidecars[0].value_len != sizeof(b->sb_bytes) ||
	    memcmp(b->observed_sb, b->sb_bytes, sizeof(b->sb_bytes)) ||
	    b->inodes[0].value_len != root_len ||
	    memcmp(b->root_bytes, expected_root_inode, root_len)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_decode(b->root_bytes, root_len,
						 &root);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_join(&owner->binding, sb, parent,
					       &root);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_birth_decode(
		b->birth_bytes[0], b->sidecars[1].value_len, &root_birth);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_birth_join(&owner->binding, sb, parent->sb_id,
					  parent->sb_uuid, parent->inode_no,
					  parent->birth_id, &root_birth);
	if (ret || root_birth.phase != REFFS_V4_ROCKSDB_BIRTH_ENABLED ||
	    root_birth.revision != root.revision) {
		ret = -EBADMSG;
		goto out;
	}
	for (size_t i = 0; i < member_count; i++) {
		const struct reffs_v4_rocksdb_edge_member *member = &members[i];
		bool preparing = member->edge.phase ==
				 REFFS_V4_ROCKSDB_EDGE_PREPARING;

		ret = reffs_v4_inode_decode(b->inode_bytes[i],
					    b->inodes[i + 1].value_len,
					    &b->staged[i]);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_birth_decode(
			b->birth_bytes[i + 1], b->sidecars[i + 2].value_len,
			&child_birth);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_birth_regular_file_join(
			&owner->binding, sb, member->child.sb_id,
			member->child.sb_uuid, member->child.inode_no,
			member->child.birth_id, &child_birth, &b->staged[i]);
		if (ret ||
		    b->staged[i].phase != (preparing ?
						   REFFS_V4_INODE_PREPARING :
						   REFFS_V4_INODE_ENABLED) ||
		    child_birth.phase !=
			    (preparing ? REFFS_V4_ROCKSDB_BIRTH_PREPARING :
					 REFFS_V4_ROCKSDB_BIRTH_ENABLED) ||
		    child_birth.revision != b->staged[i].revision ||
		    b->staged[i].metadata.parent_ino != parent->inode_no ||
		    b->sidecars[member_count + 2 + i].value_len !=
			    b->edge_lens[i] ||
		    memcmp(b->edge_bytes[i], b->expected_edges[i],
			   b->edge_lens[i])) {
			ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_rocksdb_edge_decode(
			b->edge_bytes[i],
			b->sidecars[member_count + 2 + i].value_len, &edge);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_edge_identity_join(
			&owner->binding, sb, member->child.sb_id,
			member->child.sb_uuid, parent->inode_no,
			parent->birth_id, &member->child, member->key,
			sizeof(member->key), &edge);
		if (ret)
			goto out;
	}
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto out;
	rocksdb_release_snapshot(rw.db, snapshot);
	snapshot = NULL;
	prepare_db_close(&rw);
	ret = owner_scan(owner, &observed_count, &counter);
	if (ret)
		goto out;
	if (observed_count != count || counter.high_water != high_water ||
	    sibling_index_check(owner, observed_count, parent, members,
				member_count)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = owner_pin_sb(owner, parent->sb_id);
	if (ret)
		goto out;
	memcpy(result, b->staged, member_count * sizeof(*result));
	free(b);
	return 0;
out:
	owner->poisoned = true;
	if (snapshot)
		rocksdb_release_snapshot(rw.db, snapshot);
	prepare_db_close(&rw);
free_only:
	free(b);
	return ret;
}

int reffs_v4_rocksdb_root_sibling_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_edge_member *members, size_t member_count,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_inode_record *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = sibling_inventory_locked(owner, expected_sb, expected_parent,
				       members, member_count,
				       expected_root_inode,
				       expected_root_inode_len, result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

struct nested_inventory_buffers {
	uint8_t inode_keys[3][ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_keys[3][REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t file_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t birth_bytes[3][REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_bytes[2][REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t expected_edges[2][REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t observed_sb[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	struct inventory_item inodes[3], sidecars[6];
	size_t edge_lens[2];
};

static int nested_inventory_locked(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	uint16_t expected_namespace_phase,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root_index,
	const struct reffs_v4_rocksdb_edge_member *root_dir,
	const struct reffs_v4_rocksdb_edge_member *dir_file,
	const uint8_t *expected_root_inode, size_t root_len,
	struct reffs_v4_rocksdb_directory_inode *directory_result,
	struct reffs_v4_inode_record *file_result)
{
	struct reffs_v4_rocksdb_edge_member members[2];
	struct nested_inventory_buffers *b = NULL;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth births[3];
	struct reffs_v4_rocksdb_root_inode root;
	struct reffs_v4_rocksdb_root_inode_v2 root_v2;
	struct reffs_v4_rocksdb_directory_inode directory;
	struct reffs_v4_inode_record file;
	struct reffs_v4_rocksdb_edge edges[2];
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	const rocksdb_snapshot_t *snapshot = NULL;
	size_t count, observed_count;
	uint64_t high_water;
	char sb_name[32];
	uint8_t encoded_index[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint64_t root_revision;
	int ret;

	if (!owner || !sb || !root_index || !root_dir || !dir_file ||
	    !expected_root_inode || !directory_result || !file_result ||
	    (root_len != REFFS_V4_ROCKSDB_ROOT_INODE_LEN &&
	     (root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	      root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN)) ||
	    (expected_namespace_phase != REFFS_V4_ROCKSDB_PREPARING &&
	     expected_namespace_phase != REFFS_V4_ROCKSDB_ENABLED) ||
	    owner->binding.phase != expected_namespace_phase)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	members[0] = *root_dir;
	members[1] = *dir_file;
	/* This fixed fixture has exactly one incoming edge for each non-root
	 * node. A second parent or a cycle cannot be represented as an expected
	 * graph and any extra observed edge is rejected by the exact scan. */
	if (root_index->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    root_dir->child.phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    root_dir->edge.phase != REFFS_V4_ROCKSDB_EDGE_ENABLED ||
	    memcmp(root_dir->edge.parent_birth_id, root_index->birth_id, 16) ||
	    root_dir->edge.parent_inode_no != root_index->inode_no ||
	    memcmp(dir_file->edge.parent_birth_id, root_dir->child.birth_id,
		   16) ||
	    dir_file->edge.parent_inode_no != root_dir->child.inode_no ||
	    !memcmp(dir_file->child.birth_id, root_index->birth_id, 16) ||
	    !memcmp(dir_file->child.birth_id, root_dir->child.birth_id, 16) ||
	    dir_file->child.inode_no == root_index->inode_no ||
	    dir_file->child.inode_no == root_dir->child.inode_no)
		return -EBADMSG;
	b = calloc(1, sizeof(*b));
	if (!b)
		return -ENOMEM;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, b->sb_bytes);
	if (ret)
		goto free_only;
	for (size_t i = 0; i < 3; i++) {
		const struct reffs_v4_rocksdb_birth_index *index =
			i == 0 ? root_index : &members[i - 1].child;

		ret = reffs_v4_rocksdb_birth_index_encode(
			index,
			encoded_index); /* Validate before reading storage. */
		if (ret)
			goto free_only;
		rocksdb_key_ino(b->inode_keys[i], index->inode_no);
		ret = reffs_v4_rocksdb_birth_key_encode(index->inode_no,
							b->birth_keys[i]);
		if (ret)
			goto free_only;
	}
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, b->sb_bytes);
	if (ret)
		goto free_only;
	b->inodes[0] = (struct inventory_item){ b->inode_keys[0],
						sizeof(b->inode_keys[0]),
						b->root_bytes,
						sizeof(b->root_bytes), 0 };
	b->inodes[1] = (struct inventory_item){ b->inode_keys[1],
						sizeof(b->inode_keys[1]),
						b->dir_bytes,
						sizeof(b->dir_bytes), 0 };
	b->inodes[2] = (struct inventory_item){ b->inode_keys[2],
						sizeof(b->inode_keys[2]),
						b->file_bytes,
						sizeof(b->file_bytes), 0 };
	b->sidecars[0] = (struct inventory_item){
		(const uint8_t *)REFFS_V4_ROCKSDB_SB_KEY,
		sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, b->observed_sb,
		sizeof(b->observed_sb), 0
	};
	for (size_t i = 0; i < 3; i++)
		b->sidecars[i + 1] = (struct inventory_item){
			b->birth_keys[i], sizeof(b->birth_keys[i]),
			b->birth_bytes[i], sizeof(b->birth_bytes[i]), 0
		};
	for (size_t i = 0; i < 2; i++) {
		ret = reffs_v4_rocksdb_edge_encode(&members[i].edge,
						   b->expected_edges[i],
						   sizeof(b->expected_edges[i]),
						   &b->edge_lens[i]);
		if (ret)
			goto free_only;
		b->sidecars[i + 4] = (struct inventory_item){
			members[i].key, sizeof(members[i].key),
			b->edge_bytes[i], sizeof(b->edge_bytes[i]), 0
		};
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto out;
	high_water = counter.high_water;
	ret = sibling_index_check(owner, count, root_index, members, 2);
	if (ret)
		goto out;
	ret = owner_pin_sb(owner, root_index->sb_id);
	if (ret)
		goto out;
	ret = prepare_db_open(owner, root_index->sb_id, true, &rw, sb_name);
	if (ret)
		goto out;
	snapshot = rocksdb_create_snapshot(rw.db);
	if (!snapshot) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_readoptions_set_snapshot(rw.ropts, snapshot);
	for (size_t family = 0; family < 7; family++) {
		struct inventory_item *items = NULL;
		size_t nitems = 0;

		if (family == 1) {
			items = b->inodes;
			nitems = 3;
		} else if (family == 6) {
			items = b->sidecars;
			nitems = 6;
		}
		ret = inventory_exact_family(&rw, family, items, nitems);
		if (ret)
			goto out;
	}
	if (b->sidecars[0].value_len != sizeof(b->sb_bytes) ||
	    memcmp(b->observed_sb, b->sb_bytes, sizeof(b->sb_bytes)) ||
	    b->inodes[0].value_len != root_len ||
	    memcmp(b->root_bytes, expected_root_inode, root_len)) {
		ret = -EBADMSG;
		goto out;
	}
	if (root_len == REFFS_V4_ROCKSDB_ROOT_INODE_LEN) {
		ret = reffs_v4_rocksdb_root_inode_decode(b->root_bytes,
							 root_len, &root);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_root_inode_join(&owner->binding, sb,
						       root_index, &root);
		root_revision = root.revision;
	} else {
		ret = reffs_v4_rocksdb_root_inode_v2_decode(b->root_bytes,
							    root_len, &root_v2);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb,
							  root_index, &root_v2);
		if (!ret && root_v2.inode.metadata.nlink != 3)
			ret = -EBADMSG;
		root_revision = root_v2.inode.revision;
	}
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_decode(
		b->dir_bytes, b->inodes[1].value_len, &directory);
	if (ret)
		goto out;
	ret = reffs_v4_inode_decode(b->file_bytes, b->inodes[2].value_len,
				    &file);
	if (ret)
		goto out;
	for (size_t i = 0; i < 3; i++) {
		const struct reffs_v4_rocksdb_birth_index *index =
			i == 0 ? root_index : &members[i - 1].child;
		uint64_t revision =
			i == 0 ? root_revision :
				 (i == 1 ? directory.revision : file.revision);
		uint16_t expected_phase =
			i == 2 && dir_file->edge.phase ==
						REFFS_V4_ROCKSDB_EDGE_PREPARING ?
				REFFS_V4_ROCKSDB_BIRTH_PREPARING :
				REFFS_V4_ROCKSDB_BIRTH_ENABLED;

		ret = reffs_v4_rocksdb_birth_decode(
			b->birth_bytes[i], b->sidecars[i + 1].value_len,
			&births[i]);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_birth_join(&owner->binding, sb,
						  index->sb_id, index->sb_uuid,
						  index->inode_no,
						  index->birth_id, &births[i]);
		if (ret || births[i].phase != expected_phase ||
		    births[i].revision != revision) {
			ret = -EBADMSG;
			goto out;
		}
	}
	for (size_t i = 0; i < 2; i++) {
		const struct reffs_v4_rocksdb_birth_index *parent =
			i ? &root_dir->child : root_index;

		if (b->sidecars[i + 4].value_len != b->edge_lens[i] ||
		    memcmp(b->edge_bytes[i], b->expected_edges[i],
			   b->edge_lens[i])) {
			ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_rocksdb_edge_decode(b->edge_bytes[i],
						   b->sidecars[i + 4].value_len,
						   &edges[i]);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_edge_identity_join(
			&owner->binding, sb, parent->sb_id, parent->sb_uuid,
			parent->inode_no, parent->birth_id, &members[i].child,
			members[i].key, sizeof(members[i].key), &edges[i]);
		if (ret)
			goto out;
	}
	ret = reffs_v4_rocksdb_directory_inode_join(
		&owner->binding, sb, root_index, &root_dir->child,
		root_dir->key, &edges[0], &directory);
	if (ret)
		goto out;
	if (root_len != REFFS_V4_ROCKSDB_ROOT_INODE_LEN &&
	    directory.metadata.nlink != 2) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_birth_regular_file_join(
		&owner->binding, sb, dir_file->child.sb_id,
		dir_file->child.sb_uuid, dir_file->child.inode_no,
		dir_file->child.birth_id, &births[2], &file);
	if (ret || file.metadata.parent_ino != root_dir->child.inode_no ||
	    file.phase !=
		    (dir_file->edge.phase == REFFS_V4_ROCKSDB_EDGE_PREPARING ?
			     REFFS_V4_INODE_PREPARING :
			     REFFS_V4_INODE_ENABLED)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto out;
	rocksdb_release_snapshot(rw.db, snapshot);
	snapshot = NULL;
	prepare_db_close(&rw);
	ret = owner_scan(owner, &observed_count, &counter);
	if (ret)
		goto out;
	if (observed_count != count || counter.high_water != high_water ||
	    sibling_index_check(owner, observed_count, root_index, members,
				2)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = owner_pin_sb(owner, root_index->sb_id);
	if (ret)
		goto out;
	*directory_result = directory;
	*file_result = file;
	free(b);
	return 0;
out:
	owner->poisoned = true;
	if (snapshot)
		rocksdb_release_snapshot(rw.db, snapshot);
	prepare_db_close(&rw);
free_only:
	free(b);
	return ret;
}

int reffs_v4_rocksdb_nested_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_root,
	const struct reffs_v4_rocksdb_edge_member *root_to_directory,
	const struct reffs_v4_rocksdb_edge_member *directory_to_file,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_rocksdb_directory_inode *directory_result,
	struct reffs_v4_inode_record *file_result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = nested_inventory_locked(owner, owner->binding.phase, expected_sb,
				      expected_root, root_to_directory,
				      directory_to_file, expected_root_inode,
				      expected_root_inode_len, directory_result,
				      file_result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_store_reopen_nested_disposable(
	const char *state_dir,
	const struct reffs_v4_rocksdb_binding *expected_preparing,
	size_t max_records,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_root,
	const struct reffs_v4_rocksdb_edge_member *root_to_directory,
	const struct reffs_v4_rocksdb_edge_member *directory_to_file,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_rocksdb_reservation_owner **owner_out,
	uint16_t *observed_phase,
	struct reffs_v4_rocksdb_directory_inode *directory_result,
	struct reffs_v4_inode_record *file_result)
{
	struct reffs_v4_rocksdb_reservation_owner *owner = NULL;
	struct reffs_v4_rocksdb_directory_inode directory;
	struct reffs_v4_inode_record file;
	uint16_t phase;
	int ret;

	if (!owner_out || !observed_phase || !directory_result || !file_result)
		return -EINVAL;
	ret = reffs_v4_rocksdb_reservation_owner_open_phase_disposable(
		state_dir, expected_preparing, max_records, &owner, &phase);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_nested_inventory_disposable(
		owner, expected_sb, expected_root, root_to_directory,
		directory_to_file, expected_root_inode, expected_root_inode_len,
		&directory, &file);
	if (ret) {
		reffs_v4_rocksdb_reservation_owner_close_disposable(owner);
		return ret;
	}
	*owner_out = owner;
	*observed_phase = phase;
	*directory_result = directory;
	*file_result = file;
	return 0;
}

int reffs_v4_rocksdb_two_child_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_edge_member members[2],
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	struct reffs_v4_inode_record result[2])
{
	return reffs_v4_rocksdb_root_sibling_inventory_disposable(
		owner, expected_sb, expected_parent, members, 2,
		expected_root_inode, expected_root_inode_len, result);
}

static int directory_prewrite_inventory_locked(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const uint8_t *expected_root_inode, size_t expected_root_len)
{
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_root_inode_v2 root_v2;
	struct reffs_v4_rocksdb_birth root_birth;
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	const rocksdb_snapshot_t *snapshot = NULL;
	uint8_t root_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t root_bytes[REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t observed_sb[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	struct inventory_item inode, sidecars[2];
	char sb_name[32];
	size_t count, observed_count;
	uint64_t high_water;
	int ret;

	if (!expected_root_inode ||
	    (expected_root_len != REFFS_V4_ROCKSDB_ROOT_INODE_LEN &&
	     (expected_root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	      expected_root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN)))
		return -EINVAL;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(root->inode_no, birth_key);
	if (ret)
		return ret;
	rocksdb_key_ino(root_key, root->inode_no);
	inode = (struct inventory_item){ root_key, sizeof(root_key), root_bytes,
					 sizeof(root_bytes), 0 };
	sidecars[0] = (struct inventory_item){
		(const uint8_t *)REFFS_V4_ROCKSDB_SB_KEY,
		sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, observed_sb,
		sizeof(observed_sb), 0
	};
	sidecars[1] = (struct inventory_item){ birth_key, sizeof(birth_key),
					       birth_bytes, sizeof(birth_bytes),
					       0 };
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		return ret;
	high_water = counter.high_water;
	if (count != 2 || prepare_index_check(owner, count, root, child))
		return -EBADMSG;
	ret = owner_pin_sb(owner, root->sb_id);
	if (ret)
		return ret;
	ret = prepare_db_open(owner, root->sb_id, true, &rw, sb_name);
	if (ret)
		goto out;
	snapshot = rocksdb_create_snapshot(rw.db);
	if (!snapshot) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_readoptions_set_snapshot(rw.ropts, snapshot);
	for (size_t family = 0; family < 7; family++) {
		struct inventory_item *items = NULL;
		size_t nitems = 0;

		if (family == 1) {
			items = &inode;
			nitems = 1;
		} else if (family == 6) {
			items = sidecars;
			nitems = 2;
		}
		ret = inventory_exact_family(&rw, family, items, nitems);
		if (ret)
			goto out;
	}
	if (inode.value_len != expected_root_len ||
	    sidecars[0].value_len != sizeof(sb_bytes) ||
	    sidecars[1].value_len != sizeof(birth_bytes) ||
	    memcmp(root_bytes, expected_root_inode, expected_root_len) ||
	    memcmp(observed_sb, sb_bytes, sizeof(sb_bytes))) {
		ret = -EBADMSG;
		goto out;
	}
	if (expected_root_len == REFFS_V4_ROCKSDB_ROOT_INODE_LEN) {
		ret = prepare_parent_read(&rw, &owner->binding, sb, root);
	} else {
		ret = reffs_v4_rocksdb_root_inode_v2_decode(
			root_bytes, expected_root_len, &root_v2);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb,
							  root, &root_v2);
		if (ret || root_v2.inode.metadata.nlink != 2) {
			ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_rocksdb_birth_decode(
			birth_bytes, sizeof(birth_bytes), &root_birth);
		if (ret)
			goto out;
		ret = reffs_v4_rocksdb_birth_join(&owner->binding, sb,
						  root->sb_id, root->sb_uuid,
						  root->inode_no,
						  root->birth_id, &root_birth);
		if (ret || root_birth.phase != REFFS_V4_ROCKSDB_BIRTH_ENABLED ||
		    root_birth.revision != root_v2.inode.revision) {
			ret = -EBADMSG;
			goto out;
		}
	}
	if (ret)
		goto out;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto out;
	rocksdb_release_snapshot(rw.db, snapshot);
	snapshot = NULL;
	prepare_db_close(&rw);
	ret = owner_scan(owner, &observed_count, &counter);
	if (ret)
		return ret;
	if (observed_count != count || counter.high_water != high_water ||
	    prepare_index_check(owner, observed_count, root, child))
		return -EBADMSG;
	return owner_pin_sb(owner, root->sb_id);
out:
	if (snapshot)
		rocksdb_release_snapshot(rw.db, snapshot);
	prepare_db_close(&rw);
	return ret;
}

int reffs_v4_rocksdb_directory_v2_prewrite_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const uint8_t *root_bytes, size_t root_len)
{
	int ret;

	if (!owner || !sb || !root || !child || !root_bytes ||
	    root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    memcmp(root->birth_id, sb->selected_root_id, 16))
		ret = -EINVAL;
	else if (owner->poisoned)
		ret = -EIO;
	else
		ret = directory_prewrite_inventory_locked(
			owner, sb, root, child, root_bytes, root_len);
	if (ret && ret != -EINVAL)
		owner->poisoned = true;
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int directory_prepare_write_locked(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const uint8_t *inode_bytes, size_t inode_len,
	const uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN],
	const uint8_t *edge_bytes, size_t edge_len,
	const uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN],
	const uint8_t *root_bytes, size_t root_len,
	const uint8_t root_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN])
{
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t root_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t root_birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	char sb_name[32], *err = NULL;
	int ret;

	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(child->inode_no, birth_key);
	if (ret)
		return ret;
	if (root_bytes) {
		if (!root_birth_bytes ||
		    root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
		    root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN)
			return -EINVAL;
		ret = reffs_v4_rocksdb_birth_key_encode(root->inode_no,
							root_birth_key);
		if (ret)
			return ret;
		rocksdb_key_ino(root_key, root->inode_no);
	}
	rocksdb_key_ino(inode_key, child->inode_no);
	ret = prepare_db_open(owner, child->sb_id, false, &rw, sb_name);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 6, REFFS_V4_ROCKSDB_SB_KEY,
			  sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			  sizeof(sb_bytes), false);
	if (ret)
		goto out;
	if (root_bytes) {
		ret = prepare_get(&rw, 1, root_key, sizeof(root_key),
				  root_bytes, root_len, false);
		if (!ret)
			ret = prepare_get(&rw, 6, root_birth_key,
					  sizeof(root_birth_key),
					  root_birth_bytes,
					  REFFS_V4_ROCKSDB_BIRTH_LEN, false);
	} else {
		ret = prepare_parent_read(&rw, &owner->binding, sb, root);
	}
	if (ret)
		goto out;
	ret = prepare_get(&rw, 1, inode_key, sizeof(inode_key), NULL, 0, true);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 6, birth_key, sizeof(birth_key), NULL, 0, true);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 6, edge_key, REFFS_V4_ROCKSDB_EDGE_KEY_LEN, NULL,
			  0, true);
	if (ret)
		goto out;
	ret = prepare_no_prior_edge(&rw);
	if (ret)
		goto out;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto out;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[1], (const char *)inode_key,
				  sizeof(inode_key), (const char *)inode_bytes,
				  inode_len);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)birth_key,
				  sizeof(birth_key), (const char *)birth_bytes,
				  REFFS_V4_ROCKSDB_BIRTH_LEN);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)edge_key,
				  REFFS_V4_ROCKSDB_EDGE_KEY_LEN,
				  (const char *)edge_bytes, edge_len);
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	ret = err ? -EIO : 0;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	prepare_db_close(&rw);
	if (err)
		rocksdb_free(err);
	return ret;
}

int reffs_v4_rocksdb_directory_v2_prepare_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *edge, const uint8_t *root_bytes,
	size_t root_len, enum reffs_v4_rocksdb_directory_v2_prepare_fault fault)
{
	struct reffs_v4_rocksdb_root_inode_v2 root_v2;
	struct reffs_v4_rocksdb_directory_inode cold;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	uint8_t inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t child_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t root_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	size_t inode_len, cold_len, edge_len;
	int ret;

	if (!owner || !sb || !root || !child || !prepared || !edge ||
	    !root_bytes || root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    fault < REFFS_V4_ROCKSDB_DIR_V2_PREPARE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_READBACK)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	if (owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    prepared->phase != REFFS_V4_ROCKSDB_DIR_PREPARING ||
	    edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING ||
	    prepared->metadata.parent_ino != root->inode_no ||
	    memcmp(root->birth_id, sb->selected_root_id, 16)) {
		ret = -EINVAL;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_bytes, root_len,
						    &root_v2);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &root_v2);
	if (ret || root_v2.inode.metadata.nlink != 2) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_edge_key_encode(root->birth_id, edge->cookie,
					       edge_key);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_join(
		&owner->binding, sb, root, child, edge_key, edge, prepared);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		prepared, inode_bytes, sizeof(inode_bytes), &inode_len);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_edge_encode(edge, edge_bytes, sizeof(edge_bytes),
					   &edge_len);
	if (ret)
		goto out;
	memcpy(birth.store_id, root->store_id, 16);
	memcpy(birth.sb_uuid, root->sb_uuid, 16);
	memcpy(birth.birth_id, root->birth_id, 16);
	birth.sb_id = root->sb_id;
	birth.inode_no = root->inode_no;
	birth.revision = root_v2.inode.revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ret = reffs_v4_rocksdb_birth_encode(&birth, root_birth_bytes);
	if (ret)
		goto out;
	memcpy(birth.store_id, child->store_id, 16);
	memcpy(birth.sb_uuid, child->sb_uuid, 16);
	memcpy(birth.birth_id, child->birth_id, 16);
	birth.sb_id = child->sb_id;
	birth.inode_no = child->inode_no;
	birth.revision = prepared->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_encode(&birth, child_birth_bytes);
	if (ret)
		goto out;
	ret = directory_prewrite_inventory_locked(owner, sb, root, child,
						  root_bytes, root_len);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = directory_prepare_write_locked(owner, sb, root, child,
					     inode_bytes, inode_len,
					     child_birth_bytes, edge_bytes,
					     edge_len, edge_key, root_bytes,
					     root_len, root_birth_bytes);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = inventory_child_locked(owner, sb, root, child, edge, root_bytes,
				     root_len, REFFS_V4_ROCKSDB_CHILD_PREPARED,
				     true, &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		&cold, cold_bytes, sizeof(cold_bytes), &cold_len);
	if (ret || cold_len != inode_len ||
	    memcmp(cold_bytes, inode_bytes, inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_PREPARE_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int reservation_get_expected(struct reservation_db *rw, const void *key,
				    size_t key_len, const uint8_t *expected,
				    size_t expected_len)
{
	char *err = NULL, *value;
	size_t length = 0;
	int ret;

	value = rocksdb_get_cf(rw->db, rw->ropts, rw->handles[4], key, key_len,
			       &length, &err);
	if (err)
		ret = -EIO;
	else
		ret = value && length == expected_len &&
				      !memcmp(value, expected, expected_len) ?
			      0 :
			      -EBADMSG;
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	return ret;
}

static int
publish_sb_stage(struct reffs_v4_rocksdb_reservation_owner *owner,
		 const struct reffs_v4_rocksdb_sb_binding *sb,
		 const struct reffs_v4_rocksdb_birth_index *parent,
		 const struct reffs_v4_rocksdb_birth_index *child,
		 const struct reffs_v4_rocksdb_edge *prepared_edge,
		 const uint8_t *root_bytes, size_t root_len,
		 const uint8_t *prepared_inode_bytes, size_t prepared_inode_len,
		 const uint8_t *enabled_inode_bytes, size_t enabled_inode_len,
		 const uint8_t prepared_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN],
		 const uint8_t enabled_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN],
		 const uint8_t *prepared_edge_bytes, size_t prepared_edge_len,
		 const uint8_t *enabled_edge_bytes, size_t enabled_edge_len,
		 enum reffs_v4_rocksdb_publish_test_fault fault,
		 const uint8_t root_birth_before[REFFS_V4_ROCKSDB_BIRTH_LEN],
		 const uint8_t root_birth_after[REFFS_V4_ROCKSDB_BIRTH_LEN],
		 const uint8_t *root_after_bytes, size_t root_after_len)
{
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t root_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t root_birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	char sb_name[32], *err = NULL;
	bool update_parent = root_birth_before != NULL;
	int ret;

	if (update_parent) {
		if (!root_birth_after || !root_after_bytes ||
		    root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
		    root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
		    root_after_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
		    root_after_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN)
			return -EINVAL;
		ret = reffs_v4_rocksdb_birth_key_encode(parent->inode_no,
							root_birth_key);
		if (ret)
			return ret;
	} else if (root_birth_after || root_after_bytes || root_after_len) {
		return -EINVAL;
	}
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(child->inode_no, birth_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_key_encode(parent->birth_id,
					       prepared_edge->cookie, edge_key);
	if (ret)
		return ret;
	rocksdb_key_ino(inode_key, child->inode_no);
	rocksdb_key_ino(root_key, parent->inode_no);
	ret = prepare_db_open(owner, child->sb_id, false, &rw, sb_name);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 6, REFFS_V4_ROCKSDB_SB_KEY,
			  sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			  sizeof(sb_bytes), false);
	if (ret)
		goto out;
	if (update_parent)
		ret = prepare_get(&rw, 6, root_birth_key,
				  sizeof(root_birth_key), root_birth_before,
				  REFFS_V4_ROCKSDB_BIRTH_LEN, false);
	else
		ret = prepare_parent_read(&rw, &owner->binding, sb, parent);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 1, root_key, sizeof(root_key), root_bytes,
			  root_len, false);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 1, inode_key, sizeof(inode_key),
			  prepared_inode_bytes, prepared_inode_len, false);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 6, birth_key, sizeof(birth_key),
			  prepared_birth_bytes, REFFS_V4_ROCKSDB_BIRTH_LEN,
			  false);
	if (ret)
		goto out;
	ret = prepare_get(&rw, 6, edge_key, sizeof(edge_key),
			  prepared_edge_bytes, prepared_edge_len, false);
	if (ret)
		goto out;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto out;
	if (fault == REFFS_V4_ROCKSDB_PUBLISH_FAIL_BEFORE_SB) {
		ret = -EIO;
		goto out;
	}
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[1], (const char *)inode_key,
				  sizeof(inode_key),
				  (const char *)enabled_inode_bytes,
				  enabled_inode_len);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)birth_key,
				  sizeof(birth_key),
				  (const char *)enabled_birth_bytes,
				  REFFS_V4_ROCKSDB_BIRTH_LEN);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)edge_key,
				  sizeof(edge_key),
				  (const char *)enabled_edge_bytes,
				  enabled_edge_len);
	if (update_parent) {
		rocksdb_writebatch_put_cf(batch, rw.handles[1],
					  (const char *)root_key,
					  sizeof(root_key),
					  (const char *)root_after_bytes,
					  root_after_len);
		rocksdb_writebatch_put_cf(batch, rw.handles[6],
					  (const char *)root_birth_key,
					  sizeof(root_birth_key),
					  (const char *)root_birth_after,
					  REFFS_V4_ROCKSDB_BIRTH_LEN);
	}
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	ret = err ? -EIO : 0;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	prepare_db_close(&rw);
	if (err)
		rocksdb_free(err);
	return ret;
}

int reffs_v4_rocksdb_directory_v2_enable_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *edge,
	const uint8_t *root_before_bytes, size_t root_before_len,
	const uint8_t *root_after_bytes, size_t root_after_len,
	enum reffs_v4_rocksdb_directory_v2_enable_fault fault)
{
	struct reffs_v4_rocksdb_root_inode_v2 before, after;
	struct reffs_v4_rocksdb_directory_inode enabled, cold;
	struct reffs_v4_rocksdb_edge enabled_edge;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	uint8_t prepared_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t enabled_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t prepared_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t enabled_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t root_birth_before[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t root_birth_after[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t child_birth_before[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t child_birth_after[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	size_t prepared_inode_len, enabled_inode_len, cold_inode_len;
	size_t prepared_edge_len, enabled_edge_len;
	int ret;

	if (!owner || !sb || !root || !child || !prepared || !edge ||
	    !root_before_bytes || !root_after_bytes ||
	    root_before_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_before_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    root_after_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_after_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    fault < REFFS_V4_ROCKSDB_DIR_V2_ENABLE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_READBACK)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	if (owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    prepared->phase != REFFS_V4_ROCKSDB_DIR_PREPARING ||
	    edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING ||
	    memcmp(root->birth_id, sb->selected_root_id, 16)) {
		ret = -EINVAL;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_before_bytes,
						    root_before_len, &before);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_after_bytes,
						    root_after_len, &after);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_directory_transition(&before,
								  &after);
	if (ret || before.inode.metadata.nlink != 2 ||
	    after.inode.metadata.nlink != 3) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &before);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &after);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_edge_key_encode(root->birth_id, edge->cookie,
					       edge_key);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_join(
		&owner->binding, sb, root, child, edge_key, edge, prepared);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		prepared, prepared_inode_bytes, sizeof(prepared_inode_bytes),
		&prepared_inode_len);
	if (ret)
		goto out;
	enabled = *prepared;
	enabled.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		&enabled, enabled_inode_bytes, sizeof(enabled_inode_bytes),
		&enabled_inode_len);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_edge_encode(edge, prepared_edge_bytes,
					   sizeof(prepared_edge_bytes),
					   &prepared_edge_len);
	if (ret)
		goto out;
	enabled_edge = *edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ret = reffs_v4_rocksdb_edge_encode(&enabled_edge, enabled_edge_bytes,
					   sizeof(enabled_edge_bytes),
					   &enabled_edge_len);
	if (ret)
		goto out;
	memcpy(birth.store_id, root->store_id, 16);
	memcpy(birth.sb_uuid, root->sb_uuid, 16);
	memcpy(birth.birth_id, root->birth_id, 16);
	birth.sb_id = root->sb_id;
	birth.inode_no = root->inode_no;
	birth.revision = before.inode.revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ret = reffs_v4_rocksdb_birth_encode(&birth, root_birth_before);
	if (ret)
		goto out;
	birth.revision = after.inode.revision;
	ret = reffs_v4_rocksdb_birth_encode(&birth, root_birth_after);
	if (ret)
		goto out;
	memcpy(birth.store_id, child->store_id, 16);
	memcpy(birth.sb_uuid, child->sb_uuid, 16);
	memcpy(birth.birth_id, child->birth_id, 16);
	birth.sb_id = child->sb_id;
	birth.inode_no = child->inode_no;
	birth.revision = prepared->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_encode(&birth, child_birth_before);
	if (ret)
		goto out;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ret = reffs_v4_rocksdb_birth_encode(&birth, child_birth_after);
	if (ret)
		goto out;
	ret = inventory_child_locked(owner, sb, root, child, edge,
				     root_before_bytes, root_before_len,
				     REFFS_V4_ROCKSDB_CHILD_PREPARED, true,
				     &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold, cold_inode_bytes,
						      sizeof(cold_inode_bytes),
						      &cold_inode_len);
	if (ret || cold_inode_len != prepared_inode_len ||
	    memcmp(cold_inode_bytes, prepared_inode_bytes,
		   prepared_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = publish_sb_stage(
		owner, sb, root, child, edge, root_before_bytes,
		root_before_len, prepared_inode_bytes, prepared_inode_len,
		enabled_inode_bytes, enabled_inode_len, child_birth_before,
		child_birth_after, prepared_edge_bytes, prepared_edge_len,
		enabled_edge_bytes, enabled_edge_len,
		REFFS_V4_ROCKSDB_PUBLISH_NO_FAULT, root_birth_before,
		root_birth_after, root_after_bytes, root_after_len);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = inventory_child_locked(owner, sb, root, child, &enabled_edge,
				     root_after_bytes, root_after_len,
				     REFFS_V4_ROCKSDB_CHILD_SB_ENABLED, true,
				     &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold, cold_inode_bytes,
						      sizeof(cold_inode_bytes),
						      &cold_inode_len);
	if (ret || cold_inode_len != enabled_inode_len ||
	    memcmp(cold_inode_bytes, enabled_inode_bytes, enabled_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_ENABLE_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int
publish_namespace_stage(struct reffs_v4_rocksdb_reservation_owner *owner,
			const struct reffs_v4_rocksdb_birth_index *parent,
			const struct reffs_v4_rocksdb_birth_index *child)
{
	struct reservation_db rw = { 0 };
	struct reffs_v4_rocksdb_birth_counter counter;
	rocksdb_writebatch_t *batch = NULL;
	uint8_t binding_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t parent_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t child_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t published_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t parent_key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t child_key[REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	struct reffs_v4_rocksdb_birth_index published = *child;
	char *err = NULL;
	size_t count;
	int ret;

	ret = owner_scan(owner, &count, &counter);
	if (ret)
		return ret;
	if (count != 2 || prepare_index_check(owner, count, parent, child))
		return -EBADMSG;
	ret = reffs_v4_rocksdb_binding_encode(&owner->binding, binding_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_counter_encode(&counter, counter_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_encode(parent, parent_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_encode(child, child_bytes);
	if (ret)
		return ret;
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ret = reffs_v4_rocksdb_birth_index_encode(&published, published_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_key_encode(parent->birth_id,
						      parent_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_index_key_encode(child->birth_id,
						      child_key);
	if (ret)
		return ret;
	ret = owner_path_check(owner);
	if (ret)
		return ret;
	ret = reservation_db_open(owner, &rw);
	if (ret)
		goto out;
	ret = reservation_get_expected(&rw, REFFS_V4_ROCKSDB_NS_KEY,
				       sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1,
				       binding_bytes, sizeof(binding_bytes));
	if (ret)
		goto out;
	ret = reservation_get_expected(
		&rw, REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
		sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1, counter_bytes,
		sizeof(counter_bytes));
	if (ret)
		goto out;
	ret = reservation_get_expected(&rw, parent_key, sizeof(parent_key),
				       parent_bytes, sizeof(parent_bytes));
	if (ret)
		goto out;
	ret = reservation_get_expected(&rw, child_key, sizeof(child_key),
				       child_bytes, sizeof(child_bytes));
	if (ret)
		goto out;
	ret = owner_path_check(owner);
	if (ret)
		goto out;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[4], (const char *)child_key,
				  sizeof(child_key),
				  (const char *)published_bytes,
				  sizeof(published_bytes));
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	ret = err ? -EIO : 0;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	reservation_db_close(&rw);
	if (err)
		rocksdb_free(err);
	return ret;
}

int reffs_v4_rocksdb_directory_v2_publish_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *enabled,
	const struct reffs_v4_rocksdb_edge *enabled_edge,
	const uint8_t *root_bytes, size_t root_len,
	enum reffs_v4_rocksdb_directory_v2_publish_fault fault,
	struct reffs_v4_rocksdb_birth_index *result)
{
	struct reffs_v4_rocksdb_root_inode_v2 root_v2;
	struct reffs_v4_rocksdb_directory_inode cold;
	struct reffs_v4_rocksdb_birth_index published;
	struct reffs_v4_rocksdb_birth_counter counter;
	uint8_t expected_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	size_t expected_len, cold_len, count;
	uint64_t high_water;
	int ret;

	if (!owner || !sb || !root || !child || !enabled || !enabled_edge ||
	    !root_bytes || !result ||
	    root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    fault < REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_READBACK)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	if (owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    enabled->phase != REFFS_V4_ROCKSDB_DIR_ENABLED ||
	    enabled_edge->phase != REFFS_V4_ROCKSDB_EDGE_ENABLED ||
	    memcmp(root->birth_id, sb->selected_root_id, 16)) {
		ret = -EINVAL;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_bytes, root_len,
						    &root_v2);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &root_v2);
	if (ret || root_v2.inode.metadata.nlink != 3) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_edge_key_encode(root->birth_id,
					       enabled_edge->cookie, edge_key);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_join(&owner->binding, sb, root,
						    child, edge_key,
						    enabled_edge, enabled);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		enabled, expected_inode_bytes, sizeof(expected_inode_bytes),
		&expected_len);
	if (ret)
		goto out;
	ret = inventory_child_locked(owner, sb, root, child, enabled_edge,
				     root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_SB_ENABLED, true,
				     &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		&cold, cold_inode_bytes, sizeof(cold_inode_bytes), &cold_len);
	if (ret || cold_len != expected_len ||
	    memcmp(cold_inode_bytes, expected_inode_bytes, expected_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	high_water = counter.high_water;
	if (count != 2 || prepare_index_check(owner, count, root, child)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = publish_namespace_stage(owner, root, child);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	published = *child;
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ret = inventory_child_locked(owner, sb, root, &published, enabled_edge,
				     root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_PUBLISHED, true,
				     &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		&cold, cold_inode_bytes, sizeof(cold_inode_bytes), &cold_len);
	if (ret || cold_len != expected_len ||
	    memcmp(cold_inode_bytes, expected_inode_bytes, expected_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 2 || counter.high_water != high_water ||
	    prepare_index_check(owner, count, root, &published)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_V2_PUBLISH_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = published;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_directory_v2_classify_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *reserved_child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *preparing_edge,
	const uint8_t *root_before_bytes, size_t root_before_len,
	const uint8_t *root_after_bytes, size_t root_after_len,
	enum reffs_v4_rocksdb_directory_v2_cold_state *state)
{
	struct reffs_v4_rocksdb_root_inode_v2 before, after;
	struct reffs_v4_rocksdb_directory_inode cold, expected;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth_index observed_child;
	struct reffs_v4_rocksdb_edge observed_edge, expected_edge;
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	enum reffs_v4_rocksdb_directory_v2_cold_state observed_state;
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t expected_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	char sb_name[32], *err = NULL, *value = NULL;
	size_t count, length = 0, expected_len, cold_len;
	bool found = false;
	int ret;

	if (!owner || !sb || !root || !reserved_child || !prepared ||
	    !preparing_edge || !root_before_bytes || !root_after_bytes ||
	    !state || root_before_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_before_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    root_after_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_after_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    reserved_child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    prepared->phase != REFFS_V4_ROCKSDB_DIR_PREPARING ||
	    preparing_edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	if (owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING) {
		ret = -EINVAL;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_before_bytes,
						    root_before_len, &before);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_after_bytes,
						    root_after_len, &after);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_directory_transition(&before,
								  &after);
	if (ret || before.inode.metadata.nlink != 2 ||
	    after.inode.metadata.nlink != 3) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &before);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &after);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_edge_key_encode(
		root->birth_id, preparing_edge->cookie, edge_key);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_join(&owner->binding, sb, root,
						    reserved_child, edge_key,
						    preparing_edge, prepared);
	if (ret)
		goto out;
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 2) {
		ret = -EBADMSG;
		goto poison;
	}
	observed_child = *reserved_child;
	for (size_t i = 0; i < count; i++) {
		if (!memcmp(owner->records[i].birth_id,
			    reserved_child->birth_id, 16)) {
			observed_child.phase = owner->records[i].phase;
			found = true;
			break;
		}
	}
	if (!found ||
	    (observed_child.phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
	     observed_child.phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED) ||
	    prepare_index_check(owner, count, root, &observed_child)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_pin_sb(owner, reserved_child->sb_id);
	if (ret)
		goto poison;
	ret = prepare_db_open(owner, reserved_child->sb_id, true, &rw, sb_name);
	if (ret)
		goto poison;
	value = rocksdb_get_cf(rw.db, rw.ropts, rw.handles[6],
			       (const char *)edge_key, sizeof(edge_key),
			       &length, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	if (value) {
		if (length > REFFS_V4_ROCKSDB_EDGE_MAX_LEN) {
			ret = -EBADMSG;
			goto poison;
		}
		ret = reffs_v4_rocksdb_edge_decode((const uint8_t *)value,
						   length, &observed_edge);
		if (ret)
			goto poison;
	}
	if (!value && observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED)
		observed_state = REFFS_V4_ROCKSDB_DIR_V2_COLD_EMPTY;
	else if (value &&
		 observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_PREPARING)
		observed_state = REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED;
	else if (value &&
		 observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)
		observed_state = REFFS_V4_ROCKSDB_DIR_V2_COLD_SB_ENABLED;
	else if (value &&
		 observed_child.phase == REFFS_V4_ROCKSDB_BIRTH_PUBLISHED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)
		observed_state = REFFS_V4_ROCKSDB_DIR_V2_COLD_PUBLISHED;
	else {
		ret = -EBADMSG;
		goto poison;
	}
	if (value) {
		rocksdb_free(value);
		value = NULL;
	}
	prepare_db_close(&rw);
	if (observed_state == REFFS_V4_ROCKSDB_DIR_V2_COLD_EMPTY) {
		ret = directory_prewrite_inventory_locked(owner, sb, root,
							  reserved_child,
							  root_before_bytes,
							  root_before_len);
		if (ret)
			goto poison;
	} else {
		expected = *prepared;
		expected_edge = *preparing_edge;
		if (observed_state != REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED) {
			expected.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
			expected_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		}
		ret = reffs_v4_rocksdb_directory_inode_encode(
			&expected, expected_bytes, sizeof(expected_bytes),
			&expected_len);
		if (ret)
			goto poison;
		ret = inventory_child_locked(
			owner, sb, root, &observed_child, &expected_edge,
			observed_state ==
					REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED ?
				root_before_bytes :
				root_after_bytes,
			observed_state ==
					REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED ?
				root_before_len :
				root_after_len,
			observed_state ==
					REFFS_V4_ROCKSDB_DIR_V2_COLD_PREPARED ?
				REFFS_V4_ROCKSDB_CHILD_PREPARED :
			observed_state ==
					REFFS_V4_ROCKSDB_DIR_V2_COLD_SB_ENABLED ?
				REFFS_V4_ROCKSDB_CHILD_SB_ENABLED :
				REFFS_V4_ROCKSDB_CHILD_PUBLISHED,
			true, &cold);
		if (ret)
			goto poison;
		ret = reffs_v4_rocksdb_directory_inode_encode(
			&cold, cold_bytes, sizeof(cold_bytes), &cold_len);
		if (ret || cold_len != expected_len ||
		    memcmp(cold_bytes, expected_bytes, expected_len)) {
			ret = -EBADMSG;
			goto poison;
		}
	}
	*state = observed_state;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	prepare_db_close(&rw);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int
publish_child_locked(struct reffs_v4_rocksdb_reservation_owner *owner,
		     const struct reffs_v4_rocksdb_sb_binding *sb,
		     const struct reffs_v4_rocksdb_birth_index *parent,
		     const struct reffs_v4_rocksdb_birth_index *child,
		     const struct reffs_v4_inode_record *expected_inode,
		     const struct reffs_v4_rocksdb_edge *expected_edge,
		     const uint8_t *root_bytes, size_t root_len,
		     enum reffs_v4_rocksdb_publish_test_fault fault,
		     struct reffs_v4_rocksdb_birth_index *result)
{
	struct reffs_v4_inode_record enabled_inode, cold_inode;
	struct reffs_v4_rocksdb_edge enabled_edge;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	struct reffs_v4_rocksdb_birth_index published;
	struct reffs_v4_rocksdb_birth_counter counter;
	uint8_t prepared_inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t enabled_inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t cold_inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t prepared_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t enabled_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t prepared_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t enabled_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	size_t prepared_inode_len = 0, enabled_inode_len = 0;
	size_t cold_inode_len = 0, prepared_edge_len = 0;
	size_t enabled_edge_len = 0, count;
	uint64_t high_water;
	int ret;

	if (!owner || !sb || !parent || !child || !expected_inode ||
	    !expected_edge || !root_bytes || !result ||
	    fault < REFFS_V4_ROCKSDB_PUBLISH_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_PUBLISH_FAIL_NS_READBACK ||
	    owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    parent->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    expected_inode->phase != REFFS_V4_INODE_PREPARING ||
	    expected_edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING ||
	    expected_inode->inode_no != child->inode_no ||
	    expected_inode->metadata.parent_ino != parent->inode_no)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	ret = reffs_v4_inode_encode(expected_inode, prepared_inode_bytes,
				    sizeof(prepared_inode_bytes),
				    &prepared_inode_len);
	if (ret)
		return ret;
	enabled_inode = *expected_inode;
	enabled_inode.phase = REFFS_V4_INODE_ENABLED;
	ret = reffs_v4_inode_encode(&enabled_inode, enabled_inode_bytes,
				    sizeof(enabled_inode_bytes),
				    &enabled_inode_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_encode(expected_edge, prepared_edge_bytes,
					   sizeof(prepared_edge_bytes),
					   &prepared_edge_len);
	if (ret)
		return ret;
	enabled_edge = *expected_edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ret = reffs_v4_rocksdb_edge_encode(&enabled_edge, enabled_edge_bytes,
					   sizeof(enabled_edge_bytes),
					   &enabled_edge_len);
	if (ret)
		return ret;
	memcpy(birth.store_id, child->store_id, 16);
	memcpy(birth.sb_uuid, child->sb_uuid, 16);
	memcpy(birth.birth_id, child->birth_id, 16);
	birth.sb_id = child->sb_id;
	birth.inode_no = child->inode_no;
	birth.revision = expected_inode->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_encode(&birth, prepared_birth_bytes);
	if (ret)
		return ret;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ret = reffs_v4_rocksdb_birth_encode(&birth, enabled_birth_bytes);
	if (ret)
		return ret;
	ret = inventory_child_locked(owner, sb, parent, child, expected_edge,
				     root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_PREPARED, false,
				     &cold_inode);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(&cold_inode, cold_inode_bytes,
				    sizeof(cold_inode_bytes), &cold_inode_len);
	if (ret || cold_inode_len != prepared_inode_len ||
	    memcmp(cold_inode_bytes, prepared_inode_bytes,
		   prepared_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	high_water = counter.high_water;
	ret = publish_sb_stage(owner, sb, parent, child, expected_edge,
			       root_bytes, root_len, prepared_inode_bytes,
			       prepared_inode_len, enabled_inode_bytes,
			       enabled_inode_len, prepared_birth_bytes,
			       enabled_birth_bytes, prepared_edge_bytes,
			       prepared_edge_len, enabled_edge_bytes,
			       enabled_edge_len, fault, NULL, NULL, NULL, 0);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_SB) {
		ret = -EIO;
		goto poison;
	}
	ret = inventory_child_locked(owner, sb, parent, child, &enabled_edge,
				     root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_SB_ENABLED, false,
				     &cold_inode);
	if (ret)
		goto poison;
	ret = reffs_v4_inode_encode(&cold_inode, cold_inode_bytes,
				    sizeof(cold_inode_bytes), &cold_inode_len);
	if (ret || cold_inode_len != enabled_inode_len ||
	    memcmp(cold_inode_bytes, enabled_inode_bytes, enabled_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_PUBLISH_FAIL_SB_READBACK ||
	    fault == REFFS_V4_ROCKSDB_PUBLISH_FAIL_BEFORE_NS) {
		ret = -EIO;
		goto poison;
	}
	ret = publish_namespace_stage(owner, parent, child);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_PUBLISH_FAIL_AFTER_NS) {
		ret = -EIO;
		goto poison;
	}
	published = *child;
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ret = inventory_child_locked(owner, sb, parent, &published,
				     &enabled_edge, root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_PUBLISHED, false,
				     &cold_inode);
	if (ret)
		goto poison;
	ret = reffs_v4_inode_encode(&cold_inode, cold_inode_bytes,
				    sizeof(cold_inode_bytes), &cold_inode_len);
	if (ret || cold_inode_len != enabled_inode_len ||
	    memcmp(cold_inode_bytes, enabled_inode_bytes, enabled_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 2 || counter.high_water != high_water ||
	    prepare_index_check(owner, count, parent, &published)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_pin_sb(owner, child->sb_id);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_PUBLISH_FAIL_NS_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = published;
	return 0;
poison:
	owner->poisoned = true;
	return ret;
}

int reffs_v4_rocksdb_publish_child_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *expected_sb,
	const struct reffs_v4_rocksdb_birth_index *expected_parent,
	const struct reffs_v4_rocksdb_birth_index *expected_child,
	const struct reffs_v4_inode_record *expected_inode,
	const struct reffs_v4_rocksdb_edge *expected_edge,
	const uint8_t *expected_root_inode, size_t expected_root_inode_len,
	enum reffs_v4_rocksdb_publish_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = publish_child_locked(owner, expected_sb, expected_parent,
				   expected_child, expected_inode,
				   expected_edge, expected_root_inode,
				   expected_root_inode_len, fault, result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_one_directory_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_edge *edge, const uint8_t *root_bytes,
	size_t root_len, enum reffs_v4_rocksdb_child_inventory_state state,
	struct reffs_v4_rocksdb_directory_inode *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = inventory_child_locked(owner, sb, root, child, edge, root_bytes,
				     root_len, state, true, result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int nested_file_prewrite_locked(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	struct reffs_v4_rocksdb_directory_inode *result)
{
	struct reffs_v4_rocksdb_root_inode_v2 root_v2;
	struct reffs_v4_rocksdb_directory_inode cold;
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t expected_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	size_t expected_len, cold_len;
	int ret;

	if (!owner || !sb || !root || !directory || !reserved_file ||
	    !root_edge || !expected_directory || !root_bytes || !result ||
	    root_len < REFFS_V4_ROCKSDB_ROOT_V2_MIN_LEN ||
	    root_len > REFFS_V4_ROCKSDB_ROOT_V2_MAX_LEN ||
	    owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    directory->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    reserved_file->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    expected_directory->phase != REFFS_V4_ROCKSDB_DIR_ENABLED ||
	    expected_directory->metadata.nlink != 2 ||
	    root_edge->phase != REFFS_V4_ROCKSDB_EDGE_ENABLED ||
	    memcmp(root->birth_id, sb->selected_root_id, 16) ||
	    root->sb_id != directory->sb_id ||
	    root->sb_id != reserved_file->sb_id ||
	    memcmp(root->sb_uuid, directory->sb_uuid, 16) ||
	    memcmp(root->sb_uuid, reserved_file->sb_uuid, 16) ||
	    memcmp(root->store_id, reserved_file->store_id, 16) ||
	    !memcmp(root->birth_id, reserved_file->birth_id, 16) ||
	    !memcmp(directory->birth_id, reserved_file->birth_id, 16) ||
	    reserved_file->inode_no == root->inode_no ||
	    reserved_file->inode_no == directory->inode_no)
		return -EINVAL;
	ret = reffs_v4_rocksdb_root_inode_v2_decode(root_bytes, root_len,
						    &root_v2);
	if (ret)
		return ret;
	if (root_v2.inode.metadata.nlink != 3)
		return -EBADMSG;
	ret = reffs_v4_rocksdb_edge_key_encode(root->birth_id,
					       root_edge->cookie, edge_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_directory_inode_encode(expected_directory,
						      expected_bytes,
						      sizeof(expected_bytes),
						      &expected_len);
	if (ret)
		return ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	ret = reffs_v4_rocksdb_root_inode_v2_join(&owner->binding, sb, root,
						  &root_v2);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_join(&owner->binding, sb, root,
						    directory, edge_key,
						    root_edge,
						    expected_directory);
	if (ret)
		goto out;
	ret = inventory_child_with_extra_locked(
		owner, sb, root, directory, root_edge, root_bytes, root_len,
		REFFS_V4_ROCKSDB_CHILD_PUBLISHED, true, reserved_file, &cold);
	if (ret)
		goto out;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		&cold, cold_bytes, sizeof(cold_bytes), &cold_len);
	if (ret || cold_len != expected_len ||
	    memcmp(cold_bytes, expected_bytes, expected_len)) {
		owner->poisoned = true;
		ret = -EBADMSG;
		goto out;
	}
	*result = cold;
out:
	return ret;
}

int reffs_v4_rocksdb_nested_file_prewrite_inventory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	struct reffs_v4_rocksdb_directory_inode *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = nested_file_prewrite_locked(owner, sb, root, directory,
					  reserved_file, root_edge,
					  expected_directory, root_bytes,
					  root_len, result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_nested_file_prepare_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *file_inode,
	const struct reffs_v4_rocksdb_edge *file_edge,
	enum reffs_v4_rocksdb_nested_file_prepare_fault fault,
	struct reffs_v4_rocksdb_birth *result)
{
	struct reffs_v4_rocksdb_edge_member root_member, file_member;
	struct reffs_v4_rocksdb_directory_inode cold_directory;
	struct reffs_v4_inode_record cold_file;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t expected_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_file_bytes[REFFS_V4_INODE_MAX_LEN];
	char sb_name[32], *err = NULL;
	size_t inode_len, edge_len, expected_dir_len, cold_dir_len;
	size_t cold_file_len;
	int ret;

	if (!owner || !sb || !root || !directory || !reserved_file ||
	    !root_edge || !expected_directory || !root_bytes || !file_inode ||
	    !file_edge || !result ||
	    fault < REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_READBACK ||
	    file_inode->phase != REFFS_V4_INODE_PREPARING ||
	    file_inode->metadata.parent_ino != directory->inode_no ||
	    file_edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING)
		return -EINVAL;
	ret = reffs_v4_rocksdb_edge_key_encode(directory->birth_id,
					       file_edge->cookie, edge_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_identity_join(
		&owner->binding, sb, reserved_file->sb_id,
		reserved_file->sb_uuid, directory->inode_no,
		directory->birth_id, reserved_file, edge_key, sizeof(edge_key),
		file_edge);
	if (ret)
		return ret;
	memcpy(birth.store_id, reserved_file->store_id, 16);
	memcpy(birth.sb_uuid, reserved_file->sb_uuid, 16);
	memcpy(birth.birth_id, reserved_file->birth_id, 16);
	birth.sb_id = reserved_file->sb_id;
	birth.inode_no = reserved_file->inode_no;
	birth.revision = file_inode->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_regular_file_join(
		&owner->binding, sb, reserved_file->sb_id,
		reserved_file->sb_uuid, reserved_file->inode_no,
		reserved_file->birth_id, &birth, file_inode);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(file_inode, inode_bytes,
				    sizeof(inode_bytes), &inode_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_encode(&birth, birth_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_encode(file_edge, edge_bytes,
					   sizeof(edge_bytes), &edge_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		expected_directory, expected_dir_bytes,
		sizeof(expected_dir_bytes), &expected_dir_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(reserved_file->inode_no,
						birth_key);
	if (ret)
		return ret;
	rocksdb_key_ino(inode_key, reserved_file->inode_no);
	root_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *directory,
		.edge = *root_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		root->birth_id, root_edge->cookie, root_member.key);
	if (ret)
		return ret;
	file_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *reserved_file,
		.edge = *file_edge,
	};
	memcpy(file_member.key, edge_key, sizeof(edge_key));
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = nested_file_prewrite_locked(owner, sb, root, directory,
					  reserved_file, root_edge,
					  expected_directory, root_bytes,
					  root_len, &cold_directory);
	if (ret)
		goto out;
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = prepare_db_open(owner, reserved_file->sb_id, false, &rw, sb_name);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, REFFS_V4_ROCKSDB_SB_KEY,
			  sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			  sizeof(sb_bytes), false);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 1, inode_key, sizeof(inode_key), NULL, 0, true);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, birth_key, sizeof(birth_key), NULL, 0, true);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, edge_key, sizeof(edge_key), NULL, 0, true);
	if (ret)
		goto poison;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto poison;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[1], (const char *)inode_key,
				  sizeof(inode_key), (const char *)inode_bytes,
				  inode_len);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)birth_key,
				  sizeof(birth_key), (const char *)birth_bytes,
				  sizeof(birth_bytes));
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)edge_key,
				  sizeof(edge_key), (const char *)edge_bytes,
				  edge_len);
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	rocksdb_writebatch_destroy(batch);
	batch = NULL;
	prepare_db_close(&rw);
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING, sb,
				      root, &root_member, &file_member,
				      root_bytes, root_len, &cold_directory,
				      &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != inode_len ||
	    memcmp(cold_file_bytes, inode_bytes, inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_PREPARE_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = birth;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	prepare_db_close(&rw);
	if (err)
		rocksdb_free(err);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_nested_file_enable_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *prepared_file,
	const struct reffs_v4_rocksdb_edge *prepared_edge,
	enum reffs_v4_rocksdb_nested_file_enable_fault fault,
	struct reffs_v4_rocksdb_birth *result)
{
	struct reffs_v4_rocksdb_edge_member root_member, file_member;
	struct reffs_v4_rocksdb_directory_inode cold_directory;
	struct reffs_v4_inode_record enabled_file, cold_file;
	struct reffs_v4_rocksdb_edge enabled_edge;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t inode_key[ROCKSDB_KEY_INO_SIZE];
	uint8_t birth_key[REFFS_V4_ROCKSDB_BIRTH_KEY_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	uint8_t sb_bytes[REFFS_V4_ROCKSDB_SB_BINDING_LEN];
	uint8_t birth_before[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t birth_after[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t inode_before[REFFS_V4_INODE_MAX_LEN];
	uint8_t inode_after[REFFS_V4_INODE_MAX_LEN];
	uint8_t edge_before[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t edge_after[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t cold_file_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t expected_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	char sb_name[32], *err = NULL;
	size_t inode_before_len, inode_after_len, edge_before_len;
	size_t edge_after_len, cold_file_len, expected_dir_len, cold_dir_len;
	int ret;

	if (!owner || !sb || !root || !directory || !reserved_file ||
	    !root_edge || !expected_directory || !root_bytes ||
	    !prepared_file || !prepared_edge || !result ||
	    fault < REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_READBACK ||
	    prepared_file->phase != REFFS_V4_INODE_PREPARING ||
	    prepared_edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING)
		return -EINVAL;
	ret = reffs_v4_rocksdb_edge_key_encode(directory->birth_id,
					       prepared_edge->cookie, edge_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_key_encode(reserved_file->inode_no,
						birth_key);
	if (ret)
		return ret;
	rocksdb_key_ino(inode_key, reserved_file->inode_no);
	ret = reffs_v4_rocksdb_sb_binding_encode(sb, sb_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(prepared_file, inode_before,
				    sizeof(inode_before), &inode_before_len);
	if (ret)
		return ret;
	enabled_file = *prepared_file;
	enabled_file.phase = REFFS_V4_INODE_ENABLED;
	ret = reffs_v4_inode_encode(&enabled_file, inode_after,
				    sizeof(inode_after), &inode_after_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_encode(prepared_edge, edge_before,
					   sizeof(edge_before),
					   &edge_before_len);
	if (ret)
		return ret;
	enabled_edge = *prepared_edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ret = reffs_v4_rocksdb_edge_encode(&enabled_edge, edge_after,
					   sizeof(edge_after), &edge_after_len);
	if (ret)
		return ret;
	memcpy(birth.store_id, reserved_file->store_id, 16);
	memcpy(birth.sb_uuid, reserved_file->sb_uuid, 16);
	memcpy(birth.birth_id, reserved_file->birth_id, 16);
	birth.sb_id = reserved_file->sb_id;
	birth.inode_no = reserved_file->inode_no;
	birth.revision = prepared_file->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_encode(&birth, birth_before);
	if (ret)
		return ret;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ret = reffs_v4_rocksdb_birth_encode(&birth, birth_after);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		expected_directory, expected_dir_bytes,
		sizeof(expected_dir_bytes), &expected_dir_len);
	if (ret)
		return ret;
	root_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *directory,
		.edge = *root_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		root->birth_id, root_edge->cookie, root_member.key);
	if (ret)
		return ret;
	file_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *reserved_file,
		.edge = *prepared_edge,
	};
	memcpy(file_member.key, edge_key, sizeof(edge_key));
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING, sb,
				      root, &root_member, &file_member,
				      root_bytes, root_len, &cold_directory,
				      &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != inode_before_len ||
	    memcmp(cold_file_bytes, inode_before, inode_before_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = prepare_db_open(owner, reserved_file->sb_id, false, &rw, sb_name);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, REFFS_V4_ROCKSDB_SB_KEY,
			  sizeof(REFFS_V4_ROCKSDB_SB_KEY) - 1, sb_bytes,
			  sizeof(sb_bytes), false);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 1, inode_key, sizeof(inode_key), inode_before,
			  inode_before_len, false);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, birth_key, sizeof(birth_key), birth_before,
			  sizeof(birth_before), false);
	if (ret)
		goto poison;
	ret = prepare_get(&rw, 6, edge_key, sizeof(edge_key), edge_before,
			  edge_before_len, false);
	if (ret)
		goto poison;
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto poison;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[1], (const char *)inode_key,
				  sizeof(inode_key), (const char *)inode_after,
				  inode_after_len);
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)birth_key,
				  sizeof(birth_key), (const char *)birth_after,
				  sizeof(birth_after));
	rocksdb_writebatch_put_cf(batch, rw.handles[6], (const char *)edge_key,
				  sizeof(edge_key), (const char *)edge_after,
				  edge_after_len);
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	rocksdb_writebatch_destroy(batch);
	batch = NULL;
	prepare_db_close(&rw);
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	file_member.edge = enabled_edge;
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING, sb,
				      root, &root_member, &file_member,
				      root_bytes, root_len, &cold_directory,
				      &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != inode_after_len ||
	    memcmp(cold_file_bytes, inode_after, inode_after_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_ENABLE_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = birth;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	prepare_db_close(&rw);
	if (err)
		rocksdb_free(err);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int publish_nested_file_namespace_stage(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file)
{
	struct reservation_db rw = { 0 };
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_birth_index published = *reserved_file;
	struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t binding_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t index_bytes[3][REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	uint8_t index_keys[3][REFFS_V4_ROCKSDB_BIRTH_INDEX_KEY_LEN];
	uint8_t published_bytes[REFFS_V4_ROCKSDB_BIRTH_INDEX_LEN];
	const struct reffs_v4_rocksdb_birth_index *indexes[3] = {
		root,
		directory,
		reserved_file,
	};
	char *err = NULL;
	size_t count;
	int ret;

	members[0].child = *directory;
	members[1].child = *reserved_file;
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		return ret;
	if (count != 3 ||
	    counter.high_water != reserved_file->allocation_serial ||
	    sibling_index_check(owner, count, root, members, 2))
		return -EBADMSG;
	ret = reffs_v4_rocksdb_binding_encode(&owner->binding, binding_bytes);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_birth_counter_encode(&counter, counter_bytes);
	if (ret)
		return ret;
	for (size_t i = 0; i < 3; i++) {
		ret = reffs_v4_rocksdb_birth_index_encode(indexes[i],
							  index_bytes[i]);
		if (ret)
			return ret;
		ret = reffs_v4_rocksdb_birth_index_key_encode(
			indexes[i]->birth_id, index_keys[i]);
		if (ret)
			return ret;
	}
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ret = reffs_v4_rocksdb_birth_index_encode(&published, published_bytes);
	if (ret)
		return ret;
	ret = owner_path_check(owner);
	if (ret)
		return ret;
	ret = reservation_db_open(owner, &rw);
	if (ret)
		goto out;
	ret = reservation_get_expected(&rw, REFFS_V4_ROCKSDB_NS_KEY,
				       sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1,
				       binding_bytes, sizeof(binding_bytes));
	if (ret)
		goto out;
	ret = reservation_get_expected(
		&rw, REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
		sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1, counter_bytes,
		sizeof(counter_bytes));
	if (ret)
		goto out;
	for (size_t i = 0; i < 3; i++) {
		ret = reservation_get_expected(&rw, index_keys[i],
					       sizeof(index_keys[i]),
					       index_bytes[i],
					       sizeof(index_bytes[i]));
		if (ret)
			goto out;
	}
	ret = owner_path_check(owner);
	if (ret)
		goto out;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto out;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[4],
				  (const char *)index_keys[2],
				  sizeof(index_keys[2]),
				  (const char *)published_bytes,
				  sizeof(published_bytes));
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	ret = err ? -EIO : 0;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	reservation_db_close(&rw);
	if (err)
		rocksdb_free(err);
	return ret;
}

int reffs_v4_rocksdb_nested_file_publish_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *enabled_file,
	const struct reffs_v4_rocksdb_edge *enabled_edge,
	enum reffs_v4_rocksdb_nested_file_publish_fault fault,
	struct reffs_v4_rocksdb_birth_index *result)
{
	struct reffs_v4_rocksdb_edge_member root_member, file_member;
	struct reffs_v4_rocksdb_directory_inode cold_directory;
	struct reffs_v4_inode_record cold_file;
	struct reffs_v4_rocksdb_birth_index published;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_edge_member members[2] = { 0 };
	uint8_t expected_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t expected_file_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t cold_file_bytes[REFFS_V4_INODE_MAX_LEN];
	size_t expected_dir_len, cold_dir_len, expected_file_len;
	size_t cold_file_len, count;
	uint64_t high_water;
	int ret;

	if (!owner || !sb || !root || !directory || !reserved_file ||
	    !root_edge || !expected_directory || !root_bytes || !enabled_file ||
	    !enabled_edge || !result ||
	    fault < REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_READBACK ||
	    reserved_file->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    enabled_file->phase != REFFS_V4_INODE_ENABLED ||
	    enabled_edge->phase != REFFS_V4_ROCKSDB_EDGE_ENABLED)
		return -EINVAL;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		expected_directory, expected_dir_bytes,
		sizeof(expected_dir_bytes), &expected_dir_len);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(enabled_file, expected_file_bytes,
				    sizeof(expected_file_bytes),
				    &expected_file_len);
	if (ret)
		return ret;
	root_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *directory,
		.edge = *root_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		root->birth_id, root_edge->cookie, root_member.key);
	if (ret)
		return ret;
	file_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *reserved_file,
		.edge = *enabled_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		directory->birth_id, enabled_edge->cookie, file_member.key);
	if (ret)
		return ret;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING, sb,
				      root, &root_member, &file_member,
				      root_bytes, root_len, &cold_directory,
				      &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != expected_file_len ||
	    memcmp(cold_file_bytes, expected_file_bytes, expected_file_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	high_water = counter.high_water;
	if (count != 3 || high_water != reserved_file->allocation_serial) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = publish_nested_file_namespace_stage(owner, root, directory,
						  reserved_file);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	published = *reserved_file;
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	file_member.child = published;
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING, sb,
				      root, &root_member, &file_member,
				      root_bytes, root_len, &cold_directory,
				      &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != expected_file_len ||
	    memcmp(cold_file_bytes, expected_file_bytes, expected_file_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	members[0].child = *directory;
	members[1].child = published;
	if (count != 3 || counter.high_water != high_water ||
	    sibling_index_check(owner, count, root, members, 2)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_NESTED_FILE_PUBLISH_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = published;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_nested_file_classify_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *reserved_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const uint8_t *root_bytes, size_t root_len,
	const struct reffs_v4_inode_record *prepared_file,
	const struct reffs_v4_rocksdb_edge *preparing_edge,
	enum reffs_v4_rocksdb_nested_file_cold_state *state)
{
	struct reffs_v4_rocksdb_edge_member root_member, file_member;
	struct reffs_v4_rocksdb_directory_inode cold_directory;
	struct reffs_v4_inode_record expected_file, cold_file;
	struct reffs_v4_rocksdb_birth_index observed_file;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reffs_v4_rocksdb_edge observed_edge;
	struct prepare_db rw = { .sbdirfd = -1, .dbdirfd = -1 };
	enum reffs_v4_rocksdb_nested_file_cold_state observed_state;
	uint8_t expected_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t expected_file_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t cold_file_bytes[REFFS_V4_INODE_MAX_LEN];
	char sb_name[32], *err = NULL, *value = NULL;
	size_t count, length = 0, expected_dir_len, cold_dir_len;
	size_t expected_file_len, cold_file_len;
	bool found = false;
	int ret;

	if (!owner || !sb || !root || !directory || !reserved_file ||
	    !root_edge || !expected_directory || !root_bytes ||
	    !prepared_file || !preparing_edge || !state ||
	    reserved_file->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    prepared_file->phase != REFFS_V4_INODE_PREPARING ||
	    preparing_edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING)
		return -EINVAL;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		expected_directory, expected_dir_bytes,
		sizeof(expected_dir_bytes), &expected_dir_len);
	if (ret)
		return ret;
	root_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *directory,
		.edge = *root_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		root->birth_id, root_edge->cookie, root_member.key);
	if (ret)
		return ret;
	file_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *reserved_file,
		.edge = *preparing_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		directory->birth_id, preparing_edge->cookie, file_member.key);
	if (ret)
		return ret;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 3 ||
	    counter.high_water != reserved_file->allocation_serial) {
		ret = -EBADMSG;
		goto poison;
	}
	observed_file = *reserved_file;
	for (size_t i = 0; i < count; i++) {
		if (!memcmp(owner->records[i].birth_id, reserved_file->birth_id,
			    16)) {
			observed_file.phase = owner->records[i].phase;
			found = true;
			break;
		}
	}
	if (!found ||
	    (observed_file.phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
	     observed_file.phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED)) {
		ret = -EBADMSG;
		goto poison;
	}
	file_member.child = observed_file;
	{
		struct reffs_v4_rocksdb_edge_member members[2] = {
			root_member,
			file_member,
		};

		ret = sibling_index_check(owner, count, root, members, 2);
	}
	if (ret)
		goto poison;
	ret = owner_pin_sb(owner, reserved_file->sb_id);
	if (ret)
		goto poison;
	ret = prepare_db_open(owner, reserved_file->sb_id, true, &rw, sb_name);
	if (ret)
		goto poison;
	value = rocksdb_get_cf(rw.db, rw.ropts, rw.handles[6],
			       (const char *)file_member.key,
			       sizeof(file_member.key), &length, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	ret = prepare_path_check(owner, &rw, sb_name);
	if (ret)
		goto poison;
	if (value) {
		if (length > REFFS_V4_ROCKSDB_EDGE_MAX_LEN) {
			ret = -EBADMSG;
			goto poison;
		}
		ret = reffs_v4_rocksdb_edge_decode((const uint8_t *)value,
						   length, &observed_edge);
		if (ret)
			goto poison;
	}
	if (!value && observed_file.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED)
		observed_state = REFFS_V4_ROCKSDB_NESTED_FILE_COLD_EMPTY;
	else if (value &&
		 observed_file.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_PREPARING)
		observed_state = REFFS_V4_ROCKSDB_NESTED_FILE_COLD_PREPARED;
	else if (value &&
		 observed_file.phase == REFFS_V4_ROCKSDB_BIRTH_RESERVED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)
		observed_state = REFFS_V4_ROCKSDB_NESTED_FILE_COLD_SB_ENABLED;
	else if (value &&
		 observed_file.phase == REFFS_V4_ROCKSDB_BIRTH_PUBLISHED &&
		 observed_edge.phase == REFFS_V4_ROCKSDB_EDGE_ENABLED)
		observed_state = REFFS_V4_ROCKSDB_NESTED_FILE_COLD_PUBLISHED;
	else {
		ret = -EBADMSG;
		goto poison;
	}
	if (value) {
		rocksdb_free(value);
		value = NULL;
	}
	prepare_db_close(&rw);
	if (observed_state == REFFS_V4_ROCKSDB_NESTED_FILE_COLD_EMPTY) {
		ret = nested_file_prewrite_locked(owner, sb, root, directory,
						  reserved_file, root_edge,
						  expected_directory,
						  root_bytes, root_len,
						  &cold_directory);
		if (ret)
			goto poison;
	} else {
		expected_file = *prepared_file;
		if (observed_state !=
		    REFFS_V4_ROCKSDB_NESTED_FILE_COLD_PREPARED) {
			expected_file.phase = REFFS_V4_INODE_ENABLED;
			file_member.edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
		}
		ret = reffs_v4_inode_encode(&expected_file, expected_file_bytes,
					    sizeof(expected_file_bytes),
					    &expected_file_len);
		if (ret)
			goto poison;
		ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING,
					      sb, root, &root_member,
					      &file_member, root_bytes,
					      root_len, &cold_directory,
					      &cold_file);
		if (ret)
			goto poison;
		ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
					    sizeof(cold_file_bytes),
					    &cold_file_len);
		if (ret || cold_file_len != expected_file_len ||
		    memcmp(cold_file_bytes, expected_file_bytes,
			   expected_file_len)) {
			ret = -EBADMSG;
			goto poison;
		}
	}
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	*state = observed_state;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	if (value)
		rocksdb_free(value);
	if (err)
		rocksdb_free(err);
	prepare_db_close(&rw);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

int reffs_v4_rocksdb_store_enable_nested_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *directory,
	const struct reffs_v4_rocksdb_birth_index *published_file,
	const struct reffs_v4_rocksdb_edge *root_edge,
	const struct reffs_v4_rocksdb_edge *file_edge,
	const struct reffs_v4_rocksdb_directory_inode *expected_directory,
	const struct reffs_v4_inode_record *expected_file,
	const uint8_t *root_bytes, size_t root_len,
	enum reffs_v4_rocksdb_store_enable_fault fault,
	struct reffs_v4_rocksdb_binding *result)
{
	struct reffs_v4_rocksdb_edge_member root_member, file_member;
	struct reffs_v4_rocksdb_directory_inode cold_directory;
	struct reffs_v4_inode_record cold_file;
	struct reffs_v4_rocksdb_binding enabled;
	struct reffs_v4_rocksdb_birth_counter counter;
	struct reservation_db rw = { 0 };
	rocksdb_writebatch_t *batch = NULL;
	uint8_t preparing_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t enabled_bytes[REFFS_V4_ROCKSDB_BINDING_LEN];
	uint8_t counter_bytes[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN];
	uint8_t expected_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_dir_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t expected_file_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t cold_file_bytes[REFFS_V4_INODE_MAX_LEN];
	char *err = NULL;
	size_t count, expected_dir_len, cold_dir_len;
	size_t expected_file_len, cold_file_len;
	uint64_t high_water;
	int ret;

	if (!owner || !sb || !root || !directory || !published_file ||
	    !root_edge || !file_edge || !expected_directory || !expected_file ||
	    !root_bytes || !result ||
	    fault < REFFS_V4_ROCKSDB_STORE_ENABLE_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_READBACK ||
	    published_file->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    file_edge->phase != REFFS_V4_ROCKSDB_EDGE_ENABLED ||
	    expected_file->phase != REFFS_V4_INODE_ENABLED)
		return -EINVAL;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		expected_directory, expected_dir_bytes,
		sizeof(expected_dir_bytes), &expected_dir_len);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(expected_file, expected_file_bytes,
				    sizeof(expected_file_bytes),
				    &expected_file_len);
	if (ret)
		return ret;
	root_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *directory,
		.edge = *root_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		root->birth_id, root_edge->cookie, root_member.key);
	if (ret)
		return ret;
	file_member = (struct reffs_v4_rocksdb_edge_member){
		.child = *published_file,
		.edge = *file_edge,
	};
	ret = reffs_v4_rocksdb_edge_key_encode(
		directory->birth_id, file_edge->cookie, file_member.key);
	if (ret)
		return ret;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	if (owner->poisoned) {
		ret = -EIO;
		goto out;
	}
	if (owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    owner->binding.revision != 1) {
		ret = -EINVAL;
		goto out;
	}
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_PREPARING, sb,
				      root, &root_member, &file_member,
				      root_bytes, root_len, &cold_directory,
				      &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != expected_file_len ||
	    memcmp(cold_file_bytes, expected_file_bytes, expected_file_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	high_water = counter.high_water;
	if (count != 3 || high_water != published_file->allocation_serial) {
		ret = -EBADMSG;
		goto poison;
	}
	enabled = owner->binding;
	enabled.phase = REFFS_V4_ROCKSDB_ENABLED;
	ret = reffs_v4_rocksdb_binding_encode(&owner->binding, preparing_bytes);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_binding_encode(&enabled, enabled_bytes);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_birth_counter_encode(&counter, counter_bytes);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_BEFORE_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = owner_path_check(owner);
	if (ret)
		goto poison;
	ret = reservation_db_open(owner, &rw);
	if (ret)
		goto poison;
	ret = reservation_get_expected(&rw, REFFS_V4_ROCKSDB_NS_KEY,
				       sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1,
				       preparing_bytes,
				       sizeof(preparing_bytes));
	if (ret)
		goto poison;
	ret = reservation_get_expected(
		&rw, REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY,
		sizeof(REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY) - 1, counter_bytes,
		sizeof(counter_bytes));
	if (ret)
		goto poison;
	ret = owner_path_check(owner);
	if (ret)
		goto poison;
	batch = rocksdb_writebatch_create();
	if (!batch) {
		ret = -ENOMEM;
		goto poison;
	}
	rocksdb_writebatch_put_cf(batch, rw.handles[4], REFFS_V4_ROCKSDB_NS_KEY,
				  sizeof(REFFS_V4_ROCKSDB_NS_KEY) - 1,
				  (const char *)enabled_bytes,
				  sizeof(enabled_bytes));
	rocksdb_write(rw.db, rw.wopts, batch, &err);
	if (err) {
		ret = -EIO;
		goto poison;
	}
	rocksdb_writebatch_destroy(batch);
	batch = NULL;
	reservation_db_close(&rw);
	owner->binding = enabled;
	if (fault == REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_AFTER_WRITE) {
		ret = -EIO;
		goto poison;
	}
	ret = nested_inventory_locked(owner, REFFS_V4_ROCKSDB_ENABLED, sb, root,
				      &root_member, &file_member, root_bytes,
				      root_len, &cold_directory, &cold_file);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold_directory,
						      cold_dir_bytes,
						      sizeof(cold_dir_bytes),
						      &cold_dir_len);
	if (ret || cold_dir_len != expected_dir_len ||
	    memcmp(cold_dir_bytes, expected_dir_bytes, expected_dir_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = reffs_v4_inode_encode(&cold_file, cold_file_bytes,
				    sizeof(cold_file_bytes), &cold_file_len);
	if (ret || cold_file_len != expected_file_len ||
	    memcmp(cold_file_bytes, expected_file_bytes, expected_file_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 3 || counter.high_water != high_water) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_STORE_ENABLE_FAIL_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = enabled;
	ret = 0;
	goto out;
poison:
	owner->poisoned = true;
out:
	if (batch)
		rocksdb_writebatch_destroy(batch);
	reservation_db_close(&rw);
	if (err)
		rocksdb_free(err);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}

static int publish_directory_locked(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *edge, const uint8_t *root_bytes,
	size_t root_len,
	enum reffs_v4_rocksdb_directory_publish_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result)
{
	struct reffs_v4_rocksdb_directory_inode enabled, cold;
	struct reffs_v4_rocksdb_edge enabled_edge;
	struct reffs_v4_rocksdb_birth birth = { 0 };
	struct reffs_v4_rocksdb_birth_index published;
	struct reffs_v4_rocksdb_birth_counter counter;
	uint8_t prepared_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t enabled_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t cold_inode_bytes[REFFS_V4_ROCKSDB_DIR_INODE_MAX_LEN];
	uint8_t prepared_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t enabled_edge_bytes[REFFS_V4_ROCKSDB_EDGE_MAX_LEN];
	uint8_t prepared_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t enabled_birth_bytes[REFFS_V4_ROCKSDB_BIRTH_LEN];
	uint8_t edge_key[REFFS_V4_ROCKSDB_EDGE_KEY_LEN];
	size_t prepared_inode_len = 0, enabled_inode_len = 0;
	size_t cold_inode_len = 0, prepared_edge_len = 0;
	size_t enabled_edge_len = 0, count;
	uint64_t high_water;
	int ret;

	if (!owner || !sb || !root || !child || !prepared || !edge ||
	    !root_bytes || !result ||
	    fault < REFFS_V4_ROCKSDB_DIR_PUBLISH_NO_FAULT ||
	    fault > REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_NS_READBACK ||
	    root_len != REFFS_V4_ROCKSDB_ROOT_INODE_LEN ||
	    owner->binding.phase != REFFS_V4_ROCKSDB_PREPARING ||
	    root->phase != REFFS_V4_ROCKSDB_BIRTH_PUBLISHED ||
	    child->phase != REFFS_V4_ROCKSDB_BIRTH_RESERVED ||
	    prepared->phase != REFFS_V4_ROCKSDB_DIR_PREPARING ||
	    edge->phase != REFFS_V4_ROCKSDB_EDGE_PREPARING ||
	    memcmp(root->birth_id, sb->selected_root_id, 16) ||
	    prepared->metadata.parent_ino != root->inode_no)
		return -EINVAL;
	if (owner->poisoned)
		return -EIO;
	ret = reffs_v4_rocksdb_edge_key_encode(root->birth_id, edge->cookie,
					       edge_key);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_directory_inode_join(
		&owner->binding, sb, root, child, edge_key, edge, prepared);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		prepared, prepared_inode_bytes, sizeof(prepared_inode_bytes),
		&prepared_inode_len);
	if (ret)
		return ret;
	enabled = *prepared;
	enabled.phase = REFFS_V4_ROCKSDB_DIR_ENABLED;
	ret = reffs_v4_rocksdb_directory_inode_encode(
		&enabled, enabled_inode_bytes, sizeof(enabled_inode_bytes),
		&enabled_inode_len);
	if (ret)
		return ret;
	ret = reffs_v4_rocksdb_edge_encode(edge, prepared_edge_bytes,
					   sizeof(prepared_edge_bytes),
					   &prepared_edge_len);
	if (ret)
		return ret;
	enabled_edge = *edge;
	enabled_edge.phase = REFFS_V4_ROCKSDB_EDGE_ENABLED;
	ret = reffs_v4_rocksdb_edge_encode(&enabled_edge, enabled_edge_bytes,
					   sizeof(enabled_edge_bytes),
					   &enabled_edge_len);
	if (ret)
		return ret;
	memcpy(birth.store_id, child->store_id, 16);
	memcpy(birth.sb_uuid, child->sb_uuid, 16);
	memcpy(birth.birth_id, child->birth_id, 16);
	birth.sb_id = child->sb_id;
	birth.inode_no = child->inode_no;
	birth.revision = prepared->revision;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_PREPARING;
	ret = reffs_v4_rocksdb_birth_encode(&birth, prepared_birth_bytes);
	if (ret)
		return ret;
	birth.phase = REFFS_V4_ROCKSDB_BIRTH_ENABLED;
	ret = reffs_v4_rocksdb_birth_encode(&birth, enabled_birth_bytes);
	if (ret)
		return ret;
	ret = directory_prewrite_inventory_locked(owner, sb, root, child,
						  root_bytes, root_len);
	if (ret)
		goto poison;
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	high_water = counter.high_water;
	if (count != 2 || prepare_index_check(owner, count, root, child)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_BEFORE_PREPARE) {
		ret = -EIO;
		goto poison;
	}
	ret = directory_prepare_write_locked(
		owner, sb, root, child, prepared_inode_bytes,
		prepared_inode_len, prepared_birth_bytes, prepared_edge_bytes,
		prepared_edge_len, edge_key, NULL, 0, NULL);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_PREPARE) {
		ret = -EIO;
		goto poison;
	}
	ret = inventory_child_locked(owner, sb, root, child, edge, root_bytes,
				     root_len, REFFS_V4_ROCKSDB_CHILD_PREPARED,
				     true, &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold, cold_inode_bytes,
						      sizeof(cold_inode_bytes),
						      &cold_inode_len);
	if (ret || cold_inode_len != prepared_inode_len ||
	    memcmp(cold_inode_bytes, prepared_inode_bytes,
		   prepared_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_PREPARE_READBACK) {
		ret = -EIO;
		goto poison;
	}
	ret = publish_sb_stage(
		owner, sb, root, child, edge, root_bytes, root_len,
		prepared_inode_bytes, prepared_inode_len, enabled_inode_bytes,
		enabled_inode_len, prepared_birth_bytes, enabled_birth_bytes,
		prepared_edge_bytes, prepared_edge_len, enabled_edge_bytes,
		enabled_edge_len, REFFS_V4_ROCKSDB_PUBLISH_NO_FAULT, NULL, NULL,
		NULL, 0);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_ENABLE) {
		ret = -EIO;
		goto poison;
	}
	ret = inventory_child_locked(owner, sb, root, child, &enabled_edge,
				     root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_SB_ENABLED, true,
				     &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold, cold_inode_bytes,
						      sizeof(cold_inode_bytes),
						      &cold_inode_len);
	if (ret || cold_inode_len != enabled_inode_len ||
	    memcmp(cold_inode_bytes, enabled_inode_bytes, enabled_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_ENABLE_READBACK ||
	    fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_BEFORE_NS) {
		ret = -EIO;
		goto poison;
	}
	ret = publish_namespace_stage(owner, root, child);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_AFTER_NS) {
		ret = -EIO;
		goto poison;
	}
	published = *child;
	published.phase = REFFS_V4_ROCKSDB_BIRTH_PUBLISHED;
	ret = inventory_child_locked(owner, sb, root, &published, &enabled_edge,
				     root_bytes, root_len,
				     REFFS_V4_ROCKSDB_CHILD_PUBLISHED, true,
				     &cold);
	if (ret)
		goto poison;
	ret = reffs_v4_rocksdb_directory_inode_encode(&cold, cold_inode_bytes,
						      sizeof(cold_inode_bytes),
						      &cold_inode_len);
	if (ret || cold_inode_len != enabled_inode_len ||
	    memcmp(cold_inode_bytes, enabled_inode_bytes, enabled_inode_len)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_scan(owner, &count, &counter);
	if (ret)
		goto poison;
	if (count != 2 || counter.high_water != high_water ||
	    prepare_index_check(owner, count, root, &published)) {
		ret = -EBADMSG;
		goto poison;
	}
	ret = owner_pin_sb(owner, child->sb_id);
	if (ret)
		goto poison;
	if (fault == REFFS_V4_ROCKSDB_DIR_PUBLISH_FAIL_NS_READBACK) {
		ret = -EIO;
		goto poison;
	}
	*result = published;
	return 0;
poison:
	owner->poisoned = true;
	return ret;
}

int reffs_v4_rocksdb_publish_directory_disposable(
	struct reffs_v4_rocksdb_reservation_owner *owner,
	const struct reffs_v4_rocksdb_sb_binding *sb,
	const struct reffs_v4_rocksdb_birth_index *root,
	const struct reffs_v4_rocksdb_birth_index *child,
	const struct reffs_v4_rocksdb_directory_inode *prepared,
	const struct reffs_v4_rocksdb_edge *edge, const uint8_t *root_bytes,
	size_t root_len,
	enum reffs_v4_rocksdb_directory_publish_test_fault fault,
	struct reffs_v4_rocksdb_birth_index *result)
{
	int ret;

	if (!owner)
		return -EINVAL;
	ret = pthread_mutex_lock(&owner->op_mutex);
	if (ret)
		return -ret;
	ret = publish_directory_locked(owner, sb, root, child, prepared, edge,
				       root_bytes, root_len, fault, result);
	pthread_mutex_unlock(&owner->op_mutex);
	return ret;
}
