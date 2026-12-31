/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "nfs4/v4_return_directory.h"
#include "nfs4/v4_grant_return_stage.h"
#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_issued_layout_io.h"
#include "nfs4/v4_return_outcome.h"

__attribute__((weak)) int reffs_v4_return_directory_sync_dir(int dirfd)
{
	return fsync(dirfd);
}

static void return_name(const struct reffs_v4_retained_owner *owner,
			char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN])
{
	static const char hex[] = "0123456789abcdef";
	uint64_t inode_no = owner->native.inode.inode_no;

	memcpy(name, "return-", 7);
	for (unsigned int i = 0; i < 16; i++) {
		name[7 + i] = hex[(inode_no >> (60 - 4 * i)) & 15];
		name[24 + i * 2] = hex[owner->native.inode.file_id[i] >> 4];
		name[25 + i * 2] = hex[owner->native.inode.file_id[i] & 15];
	}
	name[23] = '-';
	name[56] = '\0';
}

static bool owner_valid(const struct reffs_v4_retained_owner *owner)
{
	return owner && owner->manifest && owner->native.backend_dirfd >= 0 &&
	       owner->native.root_dirfd >= 0 &&
	       owner->native.state_dirfd >= 0 &&
	       owner->native.binding.phase == REFFS_V4_NATIVE_ENABLED &&
	       owner->native.inode.phase == REFFS_V4_INODE_ENABLED &&
	       owner->native.inode.inode_no == owner->manifest->inode_no &&
	       !memcmp(owner->native.inode.store_id,
		       owner->native.binding.store_id, 16) &&
	       !memcmp(owner->manifest->store_id,
		       owner->native.binding.store_id, 16) &&
	       !memcmp(owner->native.inode.super_id,
		       owner->native.binding.super_id, 16) &&
	       !memcmp(owner->manifest->super_id,
		       owner->native.binding.super_id, 16) &&
	       !memcmp(owner->native.inode.file_id, owner->manifest->file_id,
		       16);
}

int reffs_v4_return_directory_recheck(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory)
{
	char expected[REFFS_V4_RETURN_DIRECTORY_NAME_LEN];
	struct stat selected, held;
	int fd, ret;

	if (!owner_valid(owner) || !backend_path || !state_path || !directory ||
	    directory->dirfd < 0)
		return -EINVAL;
	return_name(owner, expected);
	if (strcmp(directory->name, expected))
		return -EXDEV;
	ret = reffs_v4_native_root_owner_recheck(&owner->native, backend_path,
						 state_path);
	if (ret)
		return ret;
	fd = openat(owner->native.state_dirfd, expected,
		    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &selected) || fstat(directory->dirfd, &held))
		ret = -errno;
	else if (!S_ISDIR(held.st_mode) || selected.st_dev != held.st_dev ||
		 selected.st_ino != held.st_ino)
		ret = -EXDEV;
	else
		ret = 0;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

int reffs_v4_return_directory_open(const struct reffs_v4_retained_owner *owner,
				   const char *backend_path,
				   const char *state_path, bool create,
				   struct reffs_v4_return_directory *directory,
				   bool *created_visible)
{
	struct reffs_v4_return_directory opened = { .dirfd = -1 };
	int ret;

	if (created_visible)
		*created_visible = false;
	if (!owner_valid(owner) || !backend_path || !*backend_path ||
	    !state_path || !*state_path || !directory || !created_visible)
		return -EINVAL;
	ret = reffs_v4_native_root_owner_recheck(&owner->native, backend_path,
						 state_path);
	if (ret)
		return ret;
	return_name(owner, opened.name);
	if (create && mkdirat(owner->native.state_dirfd, opened.name, 0700)) {
		if (errno != EEXIST)
			return -errno;
	} else if (create) {
		*created_visible = true;
	}
	opened.dirfd = openat(owner->native.state_dirfd, opened.name,
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (opened.dirfd < 0)
		return -errno;
	if (create && reffs_v4_return_directory_sync_dir(opened.dirfd)) {
		ret = -errno;
		goto out;
	}
	if (create &&
	    reffs_v4_return_directory_sync_dir(owner->native.state_dirfd)) {
		ret = -errno;
		goto out;
	}
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						&opened);
	if (ret)
		goto out;
	*directory = opened;
	return 0;
out:
	close(opened.dirfd);
	return ret;
}

int reffs_v4_return_directory_close(struct reffs_v4_return_directory *directory)
{
	int ret;

	if (!directory || directory->dirfd < 0)
		return -EINVAL;
	ret = close(directory->dirfd) ? -errno : 0;
	directory->dirfd = -1;
	return ret;
}

int reffs_v4_return_directory_inventory(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], bool *accepted_out,
	size_t capacity, size_t *count)
{
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	bool *accepted = NULL;
	size_t found = 0;
	int ret;

	if (!count || (capacity && (!names_out || !accepted_out)) ||
	    capacity > SIZE_MAX / sizeof(*names))
		return -EINVAL;
	if (capacity) {
		names = calloc(capacity, sizeof(*names));
		accepted = calloc(capacity, sizeof(*accepted));
		if (!names || !accepted) {
			ret = -ENOMEM;
			goto out;
		}
	}
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		goto out;
	struct reffs_v4_return_scope scope;

	ret = reffs_v4_return_scope_read_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.binding.state_id,
		owner->native.inode.file_id, owner->native.inode.inode_no,
		&scope);
	if (ret)
		goto out;
	ret = reffs_v4_grant_return_scan_with_outcomes_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.inode.file_id,
		owner->native.inode.inode_no, max_entries, max_batch_bytes,
		names, accepted, capacity, &found);
	if (ret)
		goto out;
	ret = reffs_v4_return_scope_read_at(
		directory->dirfd, owner->native.binding.store_id,
		owner->native.binding.super_id, owner->native.binding.state_id,
		owner->native.inode.file_id, owner->native.inode.inode_no,
		&scope);
	if (ret)
		goto out;
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		goto out;
	if (found) {
		memcpy(names_out, names, found * sizeof(*names));
		memcpy(accepted_out, accepted, found * sizeof(*accepted));
	}
	*count = found;
out:
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_obligations(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes, struct reffs_v4_repair_obligation *out,
	size_t capacity, size_t *count)
{
	struct reffs_v4_repair_obligation *staged = NULL;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	bool *accepted = NULL;
	size_t found = 0, used = 0, staged_capacity;
	int ret;

	if (!count || !max_entries || max_entries > 1024 ||
	    (capacity && !out))
		return -EINVAL;
	staged_capacity = capacity < max_entries * 32 ? capacity :
						 max_entries * 32;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	if (staged_capacity)
		staged = calloc(staged_capacity, sizeof(*staged));
	if (!names || !accepted || (staged_capacity && !staged)) {
		ret = -ENOMEM;
		goto out_free;
	}
	ret = reffs_v4_return_directory_inventory(owner, backend_path,
		state_path, directory, max_entries, max_batch_bytes,
		names, accepted, max_entries, &found);
	if (ret)
		goto out_free;
	for (size_t i = 0; i < found; i++) {
		struct reffs_v4_ioerr_receipt reports[32];
		struct reffs_v4_ioerr_batch batch;
		uint8_t seals[32 * 32];
		char outcome[REFFS_V4_RETURN_OUTCOME_NAME_LEN];

		if (!accepted[i])
			continue;
		ret = reffs_v4_return_outcome_name(names[i], outcome);
		if (ret)
			goto out_free;
		ret = reffs_v4_return_outcome_read_at(directory->dirfd,
			outcome, owner->native.binding.store_id,
			owner->native.binding.super_id,
			owner->native.inode.file_id,
			owner->native.inode.inode_no, max_batch_bytes, &batch,
			seals, sizeof(seals), reports, 32);
		if (ret)
			goto out_free;
		if (batch.receipt_count > staged_capacity - used) {
			ret = -ENOSPC;
			goto out_free;
		}
		for (uint32_t j = 0; j < batch.receipt_count; j++) {
			memcpy(staged[used].batch_name, names[i],
			       sizeof(staged[used].batch_name));
			staged[used].ordinal = j;
			staged[used++].report = reports[j];
		}
	}
	ret = reffs_v4_return_directory_recheck(owner, backend_path,
						 state_path, directory);
	if (ret)
		goto out_free;
	if (used)
		memcpy(out, staged, used * sizeof(*out));
	*count = used;
out_free:
	free(staged);
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_publish_scope(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, bool *linked)
{
	struct reffs_v4_return_scope scope;
	int ret;

	if (linked)
		*linked = false;
	if (!linked)
		return -EINVAL;
	ret = reffs_v4_return_directory_recheck(owner, backend_path, state_path,
						directory);
	if (ret)
		return ret;
	memcpy(scope.store_id, owner->native.binding.store_id, 16);
	memcpy(scope.super_id, owner->native.binding.super_id, 16);
	memcpy(scope.state_id, owner->native.binding.state_id, 16);
	memcpy(scope.file_id, owner->native.inode.file_id, 16);
	scope.inode_no = owner->native.inode.inode_no;
	ret = reffs_v4_return_scope_publish_at(directory->dirfd, temp_name,
					       &scope, linked);
	if (ret)
		return ret;
	ret = reffs_v4_return_scope_read_at(directory->dirfd, scope.store_id,
					    scope.super_id, scope.state_id,
					    scope.file_id, scope.inode_no,
					    &scope);
	if (ret)
		return ret;
	return reffs_v4_return_directory_recheck(owner, backend_path,
						 state_path, directory);
}

int reffs_v4_return_directory_publish_grant_offline(
	const struct reffs_v4_retained_owner *owner,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, const struct reffs_v4_issued_layout *grant,
	size_t max_entries, bool *linked)
{
	struct reffs_v4_issued_layout joined;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	uint8_t expected[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	uint8_t actual[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	uint8_t body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	size_t expected_len, actual_len, found;
	bool *accepted = NULL;
	int ret;

	if (linked)
		*linked = false;
	if (!owner_valid(owner) || !backend_path || !state_path ||
	    !directory || !temp_name || !grant || !linked ||
	    !max_entries || max_entries > 1024 ||
	    memcmp(grant->store_id, owner->native.binding.store_id, 16) ||
	    memcmp(grant->super_id, owner->native.binding.super_id, 16) ||
	    memcmp(grant->file_id, owner->native.inode.file_id, 16) ||
	    grant->inode_no != owner->native.inode.inode_no)
		return -EINVAL;
	ret = reffs_v4_issued_layout_body_supported(grant);
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_encode(grant, expected,
					    sizeof(expected), &expected_len);
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_name(grant, grant_name,
						 sizeof(grant_name));
	if (ret)
		return ret;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	if (!names || !accepted) {
		ret = -ENOMEM;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(owner, backend_path,
		state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
		names, accepted, max_entries, &found);
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_publish_at(directory->dirfd,
						temp_name, grant, linked);
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_read_at(directory->dirfd,
		grant_name, grant->store_id, grant->super_id, grant->file_id,
		grant->inode_no, grant->grant_serial, &joined, body,
		sizeof(body));
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_encode(&joined, actual,
					  sizeof(actual), &actual_len);
	if (ret)
		goto out;
	if (actual_len != expected_len ||
	    memcmp(expected, actual, actual_len)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(owner, backend_path,
		state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
		names, accepted, max_entries, &found);
out:
	free(accepted);
	free(names);
	return ret;
}

int reffs_v4_return_directory_accept_offline(
	const struct reffs_v4_retained_owner *owner,
	const char *backend_path, const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_prefix, const char *outcome_temp_name,
	const struct reffs_v4_ioerr_batch *proposed,
	const uint8_t *raw_body, size_t raw_body_len,
	size_t max_entries, size_t max_grants,
	struct reffs_v4_return_acceptance *acceptance,
	bool *batch_linked, bool *outcome_linked)
{
	struct reffs_v4_return_acceptance staged = { 0 };
	struct reffs_v4_ioerr_receipt receipts[32], recovered[32];
	struct reffs_v4_ioerr_batch candidate, joined;
	struct reffs_v4_return_scope scope;
	struct reffs_v4_issued_layout *grants = NULL;
	char (*names)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	uint8_t seals[32 * 32], joined_seals[32 * 32];
	uint8_t *bodies = NULL;
	bool *accepted = NULL;
	size_t grant_count, found;
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	bool matched = false;
	int ret;

	if (batch_linked)
		*batch_linked = false;
	if (outcome_linked)
		*outcome_linked = false;
	if (!owner_valid(owner) || !backend_path || !state_path ||
	    !directory || !temp_prefix || !outcome_temp_name || !proposed ||
	    !raw_body || !raw_body_len || !acceptance || !batch_linked ||
	    !outcome_linked || !max_entries || max_entries > 1024 ||
	    !max_grants || max_grants > 32 || proposed->grant_serial ||
	    memcmp(proposed->store_id, owner->native.binding.store_id, 16) ||
	    memcmp(proposed->super_id, owner->native.binding.super_id, 16) ||
	    memcmp(proposed->file_id, owner->native.inode.file_id, 16) ||
	    proposed->inode_no != owner->native.inode.inode_no)
		return -EINVAL;
	ret = reffs_v4_return_directory_recheck(owner, backend_path,
						state_path, directory);
	if (ret)
		return ret;
	ret = reffs_v4_return_scope_read_at(directory->dirfd,
		owner->native.binding.store_id,
		owner->native.binding.super_id,
		owner->native.binding.state_id,
		owner->native.inode.file_id,
		owner->native.inode.inode_no, &scope);
	if (ret)
		return ret;
	names = calloc(max_entries, sizeof(*names));
	accepted = calloc(max_entries, sizeof(*accepted));
	grants = calloc(max_grants, sizeof(*grants));
	bodies = calloc(max_grants, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	if (!names || !accepted || !grants || !bodies) {
		ret = -ENOMEM;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(owner, backend_path,
		state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
		names, accepted, max_entries, &found);
	if (ret)
		goto out;
	ret = reffs_v4_issued_layout_scan_at(directory->dirfd,
		owner->native.binding.store_id,
		owner->native.binding.super_id,
		owner->native.inode.file_id,
		owner->native.inode.inode_no,
		grants, max_grants, bodies,
		max_grants * REFFS_V4_ISSUED_LAYOUT_MAX_BODY, &grant_count);
	if (ret)
		goto out;
	candidate = *proposed;
	ret = reffs_v4_grant_return_prepare_stage_at(directory->dirfd,
		temp_prefix, grants, grant_count, raw_body, raw_body_len,
		&candidate, receipts, 32, seals, sizeof(seals), batch_linked);
	if (ret)
		goto out;
	ret = reffs_v4_ioerr_batch_name(&candidate, staged.batch_name,
					 sizeof(staged.batch_name));
	if (ret)
		goto out;
	ret = reffs_v4_return_outcome_publish_at(directory->dirfd,
		outcome_temp_name, staged.batch_name,
		owner->native.binding.store_id,
		owner->native.binding.super_id,
		owner->native.inode.file_id,
		owner->native.inode.inode_no,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, outcome_linked);
	if (ret)
		goto out;
	ret = reffs_v4_return_outcome_name(staged.batch_name, outcome_name);
	if (ret)
		goto out;
	ret = reffs_v4_return_outcome_read_at(directory->dirfd,
		outcome_name, owner->native.binding.store_id,
		owner->native.binding.super_id,
		owner->native.inode.file_id,
		owner->native.inode.inode_no,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
		&joined, joined_seals, sizeof(joined_seals),
		recovered, 32);
	if (ret)
		goto out;
	if (joined.grant_serial != candidate.grant_serial ||
	    joined.receipt_count != candidate.receipt_count ||
	    memcmp(joined.raw_body_digest, candidate.raw_body_digest, 32) ||
	    memcmp(joined_seals, seals, candidate.receipt_count * 32)) {
		ret = -EBADMSG;
		goto out;
	}
	ret = reffs_v4_return_directory_inventory(owner, backend_path,
		state_path, directory, max_entries,
		REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
		names, accepted, max_entries, &found);
	if (ret)
		goto out;
	for (size_t i = 0; i < found; i++)
		if (!strcmp(names[i], staged.batch_name) && accepted[i])
			matched = true;
	if (!matched) {
		ret = -EBADMSG;
		goto out;
	}
	staged.grant_serial = candidate.grant_serial;
	staged.receipt_count = candidate.receipt_count;
	*acceptance = staged;
out:
	free(bodies);
	free(grants);
	free(accepted);
	free(names);
	return ret;
}
