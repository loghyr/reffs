/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

/*
 * Phase 3 TDD: Superblock persistence tests.
 *
 * Tests for registry save/load round-trips, per-sb config
 * persistence, restart survival, and orphan detection.
 *
 * Each test uses a temporary directory as the state_dir.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <check.h>

#include "reffs/client_match.h"
#include "reffs/backend.h"
#include "reffs/dirent.h"
#include "reffs/fs.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/sb_registry.h"
#include "reffs/super_block.h"
#include "reffs/settings.h"
#include "fs_test_harness.h"

static char state_dir[] = "/tmp/reffs-sb-persist-XXXXXX";
static bool fail_registry_directory_sync;
static unsigned int fail_directory_sync_on_call;
static bool fail_client_rules_load;
static bool grow_registry_after_count;
static struct super_block *grown_registry_child;
static unsigned int registry_directory_sync_calls;
static unsigned int registry_write_calls;
static unsigned int short_write_call, interrupted_write_call;
static unsigned int failed_write_call, zero_write_call;
static pthread_mutex_t save_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t save_gate_cond = PTHREAD_COND_INITIALIZER;
static bool pause_first_save, release_first_save, second_save_attempting;
static unsigned int save_gate_entries;

ssize_t sb_registry_write(int fd, const void *bytes, size_t length)
{
	registry_write_calls++;
	if (registry_write_calls == interrupted_write_call) {
		errno = EINTR;
		return -1;
	}
	if (registry_write_calls == failed_write_call) {
		errno = EIO;
		return -1;
	}
	if (registry_write_calls == zero_write_call)
		return 0;
	if (registry_write_calls == short_write_call && length > 1)
		return write(fd, bytes, 1);
	return write(fd, bytes, length);
}

void sb_registry_after_count(void)
{
	pthread_mutex_lock(&save_gate_mutex);
	if (pause_first_save) {
		save_gate_entries++;
		pthread_cond_broadcast(&save_gate_cond);
		while (save_gate_entries == 1 && !release_first_save)
			pthread_cond_wait(&save_gate_cond, &save_gate_mutex);
	}
	pthread_mutex_unlock(&save_gate_mutex);
	if (!grow_registry_after_count)
		return;
	grow_registry_after_count = false;
	grown_registry_child = super_block_alloc(35, (char *)"/registry_growth",
						 REFFS_STORAGE_RAM, NULL);
}

int sb_registry_load_client_rules(const char *directory, uint64_t id,
				  struct super_block *sb)
{
	if (fail_client_rules_load)
		return -EIO;
	return sb_client_rules_load(directory, id, sb);
}

int sb_registry_sync_directory(int dirfd)
{
	registry_directory_sync_calls++;
	if (fail_registry_directory_sync ||
	    registry_directory_sync_calls == fail_directory_sync_on_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static void persist_setup(void)
{
	fail_registry_directory_sync = false;
	fail_directory_sync_on_call = 0;
	fail_client_rules_load = false;
	grow_registry_after_count = false;
	grown_registry_child = NULL;
	registry_directory_sync_calls = 0;
	registry_write_calls = 0;
	short_write_call = interrupted_write_call = 0;
	failed_write_call = zero_write_call = 0;
	pause_first_save = release_first_save = second_save_attempting = false;
	save_gate_entries = 0;
	fs_test_setup();
	ck_assert_ptr_nonnull(mkdtemp(state_dir));
}

static void persist_teardown(void)
{
	/* Clean up temp dir contents. */
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", state_dir);
	system(cmd);

	/* Reset template for next test. */
	strcpy(state_dir, "/tmp/reffs-sb-persist-XXXXXX");

	fs_test_teardown();
}

/* ------------------------------------------------------------------ */
/* Registry round-trip                                                 */
/* ------------------------------------------------------------------ */

/*
 * Intent: save the registry with a mounted child sb, then load it
 * back and verify the child sb is recreated with the correct state.
 */
START_TEST(test_registry_persist_load)
{
	/* Create a mount point and mount a child sb. */
	ck_assert_int_eq(reffs_fs_mkdir("/persist_a", 0755), 0);

	struct super_block *child = super_block_alloc(10, (char *)"/persist_a",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/persist_a"), 0);

	/* Save the registry. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);

	/* Unmount and destroy the child sb (simulate shutdown). */
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	/* Load the registry -- should recreate the sb. */
	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	/* Verify the child sb was recreated. */
	struct super_block *found = super_block_find(10);

	ck_assert_ptr_nonnull(found);
	ck_assert_uint_eq(super_block_lifecycle(found), SB_MOUNTED);
	super_block_put(found);

	/* Clean up the recreated sb. */
	found = super_block_find(10);
	if (found) {
		super_block_unmount(found);
		super_block_destroy(found);
		super_block_release_dirents(found);
		super_block_put(found);
	}

	ck_assert_int_eq(reffs_fs_rmdir("/persist_a"), 0);
}
END_TEST

START_TEST(test_registry_counter_covers_saved_native_ids)
{
	const uint32_t saved_id = 1000000;
	struct sb_registry_header hdr;
	char path[512];
	int fd;

	ck_assert_int_eq(reffs_fs_mkdir("/high_native_id", 0755), 0);
	struct super_block *child = super_block_alloc(
		saved_id, (char *)"/high_native_id", REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/high_native_id"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_gt(hdr.srh_next_id, saved_id);
	ck_assert_uint_eq(hdr.srh_count, 1);

	ck_assert_int_eq(super_block_unmount(child), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_release_dirents(child);
	super_block_put(child);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));

	/* A valid-length V1 file whose counter reissues its own entry is
	 * rejected before any saved superblock is made visible. */
	struct sb_registry_header stale = hdr;

	stale.srh_next_id = saved_id;
	ck_assert_int_eq(pwrite(fd, &stale, sizeof(stale), 0), sizeof(stale));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));
	ck_assert_int_eq(pwrite(fd, &hdr, sizeof(hdr), 0), sizeof(hdr));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	struct super_block *reloaded =
		super_block_find_for_listener(saved_id, 0);

	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(super_block_unmount(reloaded), 0);
	ck_assert_int_eq(super_block_destroy(reloaded), 0);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/high_native_id"), 0);
}
END_TEST

START_TEST(test_registry_refuses_duplicate_saved_native_ids)
{
	const uint64_t ids[2] = { 40, 41 };
	const char *paths[2] = { "/duplicate_a", "/duplicate_b" };
	struct super_block *children[2];
	struct sb_registry_header hdr;
	struct sb_registry_entry entries[2], duplicate;
	char path[512];
	int fd;

	for (size_t i = 0; i < 2; i++) {
		ck_assert_int_eq(reffs_fs_mkdir(paths[i], 0755), 0);
		children[i] = super_block_alloc(ids[i], (char *)paths[i],
						REFFS_STORAGE_RAM, NULL);
		ck_assert_ptr_nonnull(children[i]);
		ck_assert_int_eq(
			super_block_dirent_create(children[i], NULL,
						  reffs_life_action_birth),
			0);
		ck_assert_int_eq(super_block_mount(children[i], paths[i]), 0);
	}
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 2);
	ck_assert_int_eq(read(fd, entries, sizeof(entries)), sizeof(entries));
	ck_assert_uint_ne(entries[0].sre_id, entries[1].sre_id);
	for (size_t i = 0; i < 2; i++) {
		ck_assert_int_eq(super_block_unmount(children[i]), 0);
		ck_assert_int_eq(super_block_destroy(children[i]), 0);
		super_block_release_dirents(children[i]);
		super_block_put(children[i]);
	}
	duplicate = entries[1];
	duplicate.sre_id = entries[0].sre_id;
	ck_assert_int_eq(pwrite(fd, &duplicate, sizeof(duplicate),
				sizeof(hdr) + sizeof(entries[0])),
			 sizeof(duplicate));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	for (size_t i = 0; i < 2; i++)
		ck_assert_ptr_null(super_block_find_for_listener(ids[i], 0));
	ck_assert_int_eq(pwrite(fd, &entries[1], sizeof(entries[1]),
				sizeof(hdr) + sizeof(entries[0])),
			 sizeof(entries[1]));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	for (size_t i = 0; i < 2; i++) {
		struct super_block *loaded =
			super_block_find_for_listener(ids[i], 0);

		ck_assert_ptr_nonnull(loaded);
		ck_assert_int_eq(super_block_unmount(loaded), 0);
		ck_assert_int_eq(super_block_destroy(loaded), 0);
		super_block_release_dirents(loaded);
		super_block_put(loaded);
		ck_assert_int_eq(reffs_fs_rmdir(paths[i]), 0);
	}
}
END_TEST

START_TEST(test_registry_refuses_reserved_saved_native_ids)
{
	const uint64_t saved_id = 42;
	const uint64_t reserved[] = { 0, SUPER_BLOCK_ROOT_ID,
				      SB_REGISTRY_FIRST_ID - 1 };
	struct sb_registry_header hdr;
	struct sb_registry_entry entry, changed;
	struct super_block *child, *loaded;
	char path[512];
	int fd;

	ck_assert_int_eq(reffs_fs_mkdir("/reserved_id", 0755), 0);
	child = super_block_alloc(saved_id, (char *)"/reserved_id",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/reserved_id"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_uint_eq(entry.sre_id, saved_id);
	ck_assert_int_eq(super_block_unmount(child), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_release_dirents(child);
	super_block_put(child);

	for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
		changed = entry;
		changed.sre_id = reserved[i];
		ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed),
					sizeof(hdr)),
				 sizeof(changed));
		ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
		ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));
	}
	ck_assert_int_eq(pwrite(fd, &entry, sizeof(entry), sizeof(hdr)),
			 sizeof(entry));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	loaded = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_int_eq(super_block_unmount(loaded), 0);
	ck_assert_int_eq(super_block_destroy(loaded), 0);
	super_block_release_dirents(loaded);
	super_block_put(loaded);
	ck_assert_int_eq(reffs_fs_rmdir("/reserved_id"), 0);
}
END_TEST

START_TEST(test_registry_refuses_unbounded_saved_paths)
{
	const uint64_t saved_id = 43;
	struct sb_registry_header hdr;
	struct sb_registry_entry entry, changed;
	struct super_block *child, *loaded;
	char path[512];
	int fd;

	ck_assert_int_eq(reffs_fs_mkdir("/bounded_path", 0755), 0);
	child = super_block_alloc(saved_id, (char *)"/bounded_path",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/bounded_path"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_int_eq(super_block_unmount(child), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_release_dirents(child);
	super_block_put(child);

	changed = entry;
	memset(changed.sre_path, 'x', sizeof(changed.sre_path));
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));

	changed = entry;
	memset(changed.sre_backend_path, 'x', sizeof(changed.sre_backend_path));
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));

	changed = entry;
	changed.sre_path[0] = '\0';
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));

	ck_assert_int_eq(pwrite(fd, &entry, sizeof(entry), sizeof(hdr)),
			 sizeof(entry));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	loaded = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_int_eq(super_block_unmount(loaded), 0);
	ck_assert_int_eq(super_block_destroy(loaded), 0);
	super_block_release_dirents(loaded);
	super_block_put(loaded);
	ck_assert_int_eq(reffs_fs_rmdir("/bounded_path"), 0);
}
END_TEST

START_TEST(test_registry_refuses_live_native_identity_collision)
{
	const uint64_t saved_id = 44;
	struct super_block *saved, *other, *found;
	uuid_t saved_uuid;

	ck_assert_int_eq(reffs_fs_mkdir("/saved_identity", 0755), 0);
	saved = super_block_alloc(saved_id, (char *)"/saved_identity",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(saved);
	uuid_generate(saved->sb_uuid);
	uuid_copy(saved_uuid, saved->sb_uuid);
	ck_assert_int_eq(super_block_dirent_create(saved, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(saved, "/saved_identity"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	/* A repeated load of the same live identity remains idempotent. */
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	ck_assert_int_eq(super_block_unmount(saved), 0);
	ck_assert_int_eq(super_block_destroy(saved), 0);
	super_block_release_dirents(saved);
	super_block_put(saved);

	other = super_block_alloc(saved_id, (char *)"/other_identity",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(other);
	uuid_copy(other->sb_uuid, saved_uuid);
	ck_assert_int_eq(sb_registry_load(state_dir), -EEXIST);
	found = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_eq(found, other);
	super_block_put(found);
	ck_assert_int_eq(super_block_destroy(other), 0);
	super_block_put(other);

	other = super_block_alloc(saved_id, (char *)"/saved_identity",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(other);
	uuid_copy(other->sb_uuid, saved_uuid);
	other->sb_uuid[0] ^= 1;
	ck_assert_int_ne(uuid_compare(other->sb_uuid, saved_uuid), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), -EEXIST);
	found = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_eq(found, other);
	super_block_put(found);
	ck_assert_int_eq(super_block_destroy(other), 0);
	super_block_put(other);

	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	found = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_nonnull(found);
	ck_assert_int_eq(uuid_compare(found->sb_uuid, saved_uuid), 0);
	ck_assert_int_eq(super_block_unmount(found), 0);
	ck_assert_int_eq(super_block_destroy(found), 0);
	super_block_release_dirents(found);
	super_block_put(found);
	ck_assert_int_eq(reffs_fs_rmdir("/saved_identity"), 0);
}
END_TEST

START_TEST(test_registry_refuses_unrepresentable_array_counts)
{
	const uint64_t saved_id = 45;
	struct sb_registry_header hdr;
	struct sb_registry_entry entry, changed;
	struct super_block *child, *loaded;
	struct stat before, after;
	char path[512];
	int fd;

	ck_assert_int_eq(reffs_fs_mkdir("/bounded_arrays", 0755), 0);
	child = super_block_alloc(saved_id, (char *)"/bounded_arrays",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/bounded_arrays"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);

	child->sb_nall_flavors = SB_REGISTRY_MAX_FLAVORS + 1;
	ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
	child->sb_nall_flavors = 0;
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);
	child->sb_ndstores = SB_REGISTRY_MAX_DSTORES + 1;
	ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
	child->sb_ndstores = 0;
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);

	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_int_eq(super_block_unmount(child), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_release_dirents(child);
	super_block_put(child);

	changed = entry;
	changed.sre_nflavors = SB_REGISTRY_MAX_FLAVORS + 1;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));
	changed = entry;
	changed.sre_ndstores = SB_REGISTRY_MAX_DSTORES + 1;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));

	ck_assert_int_eq(pwrite(fd, &entry, sizeof(entry), sizeof(hdr)),
			 sizeof(entry));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	loaded = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_int_eq(super_block_unmount(loaded), 0);
	ck_assert_int_eq(super_block_destroy(loaded), 0);
	super_block_release_dirents(loaded);
	super_block_put(loaded);
	ck_assert_int_eq(reffs_fs_rmdir("/bounded_arrays"), 0);
}
END_TEST

START_TEST(test_registry_save_refuses_truncated_paths)
{
	char fit[SB_REGISTRY_MAX_PATH], over[SB_REGISTRY_MAX_PATH + 1];
	struct sb_registry_header hdr;
	struct sb_registry_entry entry;
	struct super_block *child;
	struct stat before, after;
	char path[512];
	int fd;

	memset(fit, 'a', sizeof(fit));
	fit[0] = '/';
	fit[sizeof(fit) - 1] = '\0';
	memset(over, 'b', sizeof(over));
	over[0] = '/';
	over[sizeof(over) - 1] = '\0';
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	child = super_block_alloc(46, fit, REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_str_eq(entry.sre_path, fit);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_put(child);
	ck_assert_int_eq(stat(path, &before), 0);

	child = super_block_alloc(46, over, REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(sb_registry_save(state_dir), -ENAMETOOLONG);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_put(child);

	child = super_block_alloc(47, (char *)"/backend_bounds",
				  REFFS_STORAGE_RAM, over);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(sb_registry_save(state_dir), -ENAMETOOLONG);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_put(child);

	child = super_block_alloc(47, (char *)"/backend_bounds",
				  REFFS_STORAGE_RAM, fit);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_str_eq(entry.sre_backend_path, fit);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_put(child);
}
END_TEST

START_TEST(test_registry_preflights_saved_state_and_storage)
{
	const uint64_t ids[2] = { 48, 49 };
	const char *paths[2] = { "/shape_a", "/shape_b" };
	struct super_block *children[2];
	struct sb_registry_header hdr;
	struct sb_registry_entry entries[2], changed;
	char path[512];
	int fd;

	for (size_t i = 0; i < 2; i++) {
		ck_assert_int_eq(reffs_fs_mkdir(paths[i], 0755), 0);
		children[i] = super_block_alloc(ids[i], (char *)paths[i],
						REFFS_STORAGE_RAM, NULL);
		ck_assert_ptr_nonnull(children[i]);
		ck_assert_int_eq(
			super_block_dirent_create(children[i], NULL,
						  reffs_life_action_birth),
			0);
		ck_assert_int_eq(super_block_mount(children[i], paths[i]), 0);
	}
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 2);
	ck_assert_int_eq(read(fd, entries, sizeof(entries)), sizeof(entries));
	for (size_t i = 0; i < 2; i++) {
		ck_assert_int_eq(super_block_unmount(children[i]), 0);
		ck_assert_int_eq(super_block_destroy(children[i]), 0);
		super_block_release_dirents(children[i]);
		super_block_put(children[i]);
	}

	changed = entries[1];
	changed.sre_state = SB_DESTROYED;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed),
				sizeof(hdr) + sizeof(entries[0])),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	for (size_t i = 0; i < 2; i++)
		ck_assert_ptr_null(super_block_find_for_listener(ids[i], 0));

	changed = entries[1];
	changed.sre_storage_type = REFFS_STORAGE_FUSE;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed),
				sizeof(hdr) + sizeof(entries[0])),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	for (size_t i = 0; i < 2; i++)
		ck_assert_ptr_null(super_block_find_for_listener(ids[i], 0));

	ck_assert_int_eq(pwrite(fd, &entries[1], sizeof(entries[1]),
				sizeof(hdr) + sizeof(entries[0])),
			 sizeof(entries[1]));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	for (size_t i = 0; i < 2; i++) {
		struct super_block *loaded =
			super_block_find_for_listener(ids[i], 0);

		ck_assert_ptr_nonnull(loaded);
		ck_assert_int_eq(super_block_unmount(loaded), 0);
		ck_assert_int_eq(super_block_destroy(loaded), 0);
		super_block_release_dirents(loaded);
		super_block_put(loaded);
		ck_assert_int_eq(reffs_fs_rmdir(paths[i]), 0);
	}
}
END_TEST

START_TEST(test_registry_save_refuses_reserved_native_ids)
{
	const uint64_t reserved[] = { 0, SB_REGISTRY_FIRST_ID - 1 };
	struct sb_registry_header hdr;
	struct sb_registry_entry entry;
	struct super_block *child;
	struct stat before, after;
	char path[512];
	int fd;

	/* The pre-existing root is intentionally absent from this snapshot. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	for (size_t i = 0; i < sizeof(reserved) / sizeof(reserved[0]); i++) {
		child = super_block_alloc(reserved[i],
					  (char *)"/reserved_native",
					  REFFS_STORAGE_RAM, NULL);
		ck_assert_ptr_nonnull(child);
		ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
		ck_assert_int_eq(stat(path, &after), 0);
		ck_assert_uint_eq(after.st_ino, before.st_ino);
		ck_assert_int_eq(super_block_destroy(child), 0);
		super_block_put(child);
	}
	child = super_block_alloc(SB_REGISTRY_FIRST_ID - 1,
				  (char *)"/proxy_reserved", REFFS_STORAGE_RAM,
				  NULL);
	ck_assert_ptr_nonnull(child);
	child->sb_listener_id = 1;
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_put(child);

	child = super_block_alloc(SB_REGISTRY_FIRST_ID, (char *)"/first_native",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_uint_eq(entry.sre_id, SB_REGISTRY_FIRST_ID);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_put(child);
}
END_TEST

START_TEST(test_registry_preflights_layout_policy)
{
	const uint64_t saved_id = 61;
	const struct reffs_coding_spec coding = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 2,
	};
	struct sb_registry_header hdr;
	struct sb_registry_entry entry, changed;
	struct super_block *child, *loaded;
	struct stat before, after;
	char path[512];
	int fd;

	ck_assert_int_eq(reffs_fs_mkdir("/policy_saved", 0755), 0);
	child = super_block_alloc(saved_id, (char *)"/policy_saved",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	child->sb_layout_types = SB_LAYOUT_FLEX_FILES_V2;
	child->sb_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32;
	ck_assert_int_eq(super_block_set_default_coding(child, &coding), 0);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/policy_saved"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);

	child->sb_layout_types |= 1U << 31;
	ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
	child->sb_layout_types = SB_LAYOUT_FLEX_FILES_V2;
	child->sb_checksum_algorithm = LAYOUT_CHECKSUM_ALG_BLAKE3 + 1;
	ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
	child->sb_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32;
	child->sb_default_coding.cs_m = 1;
	ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
	child->sb_default_coding = coding;
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);

	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_int_eq(super_block_unmount(child), 0);
	ck_assert_int_eq(super_block_destroy(child), 0);
	super_block_release_dirents(child);
	super_block_put(child);

	changed = entry;
	changed.sre_layout_types |= 1U << 31;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));
	changed = entry;
	changed.sre_checksum_algorithm = LAYOUT_CHECKSUM_ALG_BLAKE3 + 1;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));
	changed = entry;
	changed.sre_default_coding.cs_m = 1;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed), sizeof(hdr)),
			 sizeof(changed));
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find_for_listener(saved_id, 0));

	ck_assert_int_eq(pwrite(fd, &entry, sizeof(entry), sizeof(hdr)),
			 sizeof(entry));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	loaded = super_block_find_for_listener(saved_id, 0);
	ck_assert_ptr_nonnull(loaded);
	ck_assert_uint_eq(loaded->sb_layout_types, SB_LAYOUT_FLEX_FILES_V2);
	ck_assert_uint_eq(loaded->sb_checksum_algorithm,
			  LAYOUT_CHECKSUM_ALG_CRC32);
	ck_assert_int_eq(loaded->sb_default_coding.cs_encoding_type,
			 REFFS_ENCODING_REPLICATED);
	ck_assert_uint_eq(loaded->sb_default_coding.cs_k, 2);
	ck_assert_uint_eq(loaded->sb_default_coding.cs_m, 0);
	ck_assert_int_eq(super_block_unmount(loaded), 0);
	ck_assert_int_eq(super_block_destroy(loaded), 0);
	super_block_release_dirents(loaded);
	super_block_put(loaded);
	ck_assert_int_eq(reffs_fs_rmdir("/policy_saved"), 0);
}
END_TEST

START_TEST(test_registry_save_refuses_duplicate_live_native_ids)
{
	struct sb_registry_header before, after;
	struct super_block *first, *second;
	struct stat st;
	char path[512];
	int fd;

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(fstat(fd, &st), 0);
	ck_assert_int_eq(st.st_size, sizeof(before));
	ck_assert_int_eq(read(fd, &before, sizeof(before)), sizeof(before));
	ck_assert_int_eq(close(fd), 0);

	first = super_block_alloc(50, (char *)"/duplicate_live_a",
				  REFFS_STORAGE_RAM, NULL);
	second = super_block_alloc(50, (char *)"/duplicate_live_b",
				   REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(first);
	ck_assert_ptr_nonnull(second);
	ck_assert_int_eq(sb_registry_save(state_dir), -EEXIST);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(fstat(fd, &st), 0);
	ck_assert_int_eq(st.st_size, sizeof(after));
	ck_assert_int_eq(read(fd, &after, sizeof(after)), sizeof(after));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(memcmp(&before, &after, sizeof(before)), 0);
	ck_assert_int_eq(super_block_destroy(first), 0);
	ck_assert_int_eq(super_block_destroy(second), 0);
	super_block_put(first);
	super_block_put(second);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
}
END_TEST

START_TEST(test_registry_ignores_proxy_id_overlap)
{
	struct sb_client_rule native_rule = { 0 }, proxy_rule = { 0 };
	struct super_block loaded_rules = { 0 };
	struct sb_registry_header hdr;
	struct sb_registry_entry entry;
	char path[512];

	/* Put the proxy first so an unscoped ID lookup selects it. */
	struct super_block *proxy = super_block_alloc(
		10, (char *)"/proxy_overlap", REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(proxy);
	proxy->sb_listener_id = 1;
	strcpy(proxy_rule.scr_match, "proxy");
	super_block_set_client_rules(proxy, &proxy_rule, 1);

	ck_assert_int_eq(reffs_fs_mkdir("/native_overlap", 0755), 0);
	struct super_block *native = super_block_alloc(
		10, (char *)"/native_overlap", REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(native);
	uuid_generate(native->sb_uuid);
	strcpy(native_rule.scr_match, "native");
	super_block_set_client_rules(native, &native_rule, 1);
	ck_assert_int_eq(super_block_dirent_create(native, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(native, "/native_overlap"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	int fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &hdr, sizeof(hdr)), sizeof(hdr));
	ck_assert_uint_eq(hdr.srh_version, SB_REGISTRY_VERSION);
	ck_assert_uint_eq(hdr.srh_count, 1);
	ck_assert_int_eq(read(fd, &entry, sizeof(entry)), sizeof(entry));
	ck_assert_str_eq(entry.sre_path, "/native_overlap");
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_client_rules_load(state_dir, 10, &loaded_rules), 0);
	ck_assert_uint_eq(loaded_rules.sb_nclient_rules, 1);
	ck_assert_str_eq(loaded_rules.sb_client_rules[0].scr_match, "native");

	ck_assert_int_eq(super_block_unmount(native), 0);
	ck_assert_int_eq(super_block_destroy(native), 0);
	super_block_release_dirents(native);
	super_block_put(native);
	ck_assert_ptr_null(super_block_find_for_listener(10, 0));
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	struct super_block *reloaded = super_block_find_for_listener(10, 0);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert_str_eq(reloaded->sb_path, "/native_overlap");
	struct super_block *found_proxy = super_block_find_for_listener(10, 1);
	ck_assert_ptr_nonnull(found_proxy);
	super_block_put(found_proxy);
	ck_assert_int_eq(super_block_unmount(reloaded), 0);
	ck_assert_int_eq(super_block_destroy(reloaded), 0);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(super_block_destroy(proxy), 0);
	super_block_put(proxy);
	ck_assert_int_eq(reffs_fs_rmdir("/native_overlap"), 0);
}
END_TEST

/*
 * Intent: save with no child sbs, load succeeds with empty registry.
 */
START_TEST(test_registry_empty_round_trip)
{
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
}
END_TEST

START_TEST(test_registry_v1_writer_preserves_newer_version)
{
	struct sb_registry_header original, newer, actual;
	struct stat before, after;
	char path[512];
	int fd;

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &original, sizeof(original)),
			 sizeof(original));
	newer = original;
	newer.srh_version++;
	ck_assert_int_eq(pwrite(fd, &newer, sizeof(newer), 0), sizeof(newer));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(stat(path, &before), 0);

	ck_assert_int_eq(sb_registry_save(state_dir), -EINVAL);
	ck_assert_uint_eq(sb_registry_alloc_id(state_dir), 0);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &actual, sizeof(actual)), sizeof(actual));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_uint_eq(actual.srh_version, newer.srh_version);
	ck_assert_uint_eq(actual.srh_next_id, newer.srh_next_id);

	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &original, sizeof(original), 0),
			 sizeof(original));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
}
END_TEST

START_TEST(test_registry_refuses_growth_between_snapshot_passes)
{
	char path[512];
	struct stat before, after;
	struct super_block *found;

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	grow_registry_after_count = true;
	ck_assert_int_eq(sb_registry_save(state_dir), -EAGAIN);
	ck_assert_ptr_nonnull(grown_registry_child);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);
	found = super_block_find(35);
	ck_assert_ptr_nonnull(found);
	super_block_put(found);

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert(after.st_ino != before.st_ino);
	ck_assert_int_eq(super_block_destroy(grown_registry_child), 0);
	super_block_put(grown_registry_child);
	grown_registry_child = NULL;
	rcu_barrier();
}
END_TEST

START_TEST(test_registry_empty_file_refuses_trailing_bytes)
{
	char path[512];
	const char extra = 'x';

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	int fd = open(path, O_RDWR);

	ck_assert_int_ge(fd, 0);
	off_t exact_size = lseek(fd, 0, SEEK_END);

	ck_assert_int_ge(exact_size, 0);
	ck_assert_int_eq(write(fd, &extra, sizeof(extra)), sizeof(extra));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);

	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(ftruncate(fd, exact_size), 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
}
END_TEST

START_TEST(test_registry_entries_refuse_trailing_bytes)
{
	char path[512];
	const char extra = 'x';
	struct super_block *child;

	ck_assert_int_eq(reffs_fs_mkdir("/registry_extra", 0755), 0);
	child = super_block_alloc(34, (char *)"/registry_extra",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/registry_extra"), 0);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	rcu_barrier();

	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	int fd = open(path, O_RDWR);

	ck_assert_int_ge(fd, 0);
	off_t exact_size = lseek(fd, 0, SEEK_END);

	ck_assert_int_ge(exact_size, 0);
	ck_assert_int_eq(write(fd, &extra, sizeof(extra)), sizeof(extra));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), -EINVAL);
	ck_assert_ptr_null(super_block_find(34));

	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(ftruncate(fd, exact_size), 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	child = super_block_find(34);
	ck_assert_ptr_nonnull(child);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	ck_assert_int_eq(reffs_fs_rmdir("/registry_extra"), 0);
}
END_TEST

START_TEST(test_registry_post_rename_sync_failure)
{
	char path[512];

	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	fail_registry_directory_sync = true;
	ck_assert_int_eq(sb_registry_save(state_dir), -EIO);
	ck_assert_uint_eq(registry_directory_sync_calls, 1);
	ck_assert_int_eq(access(path, F_OK), 0);
	/* The linked file is readable, but the failed sync did not prove
	 * its directory entry durable. A new successful save must do so. */
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	fail_registry_directory_sync = false;
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_uint_eq(registry_directory_sync_calls, 2);
}
END_TEST

START_TEST(test_client_rules_post_rename_sync_failure)
{
	struct super_block empty = { 0 };
	char path[512];

	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/sb_42.clients",
				  state_dir),
			 (int)sizeof(path));
	fail_registry_directory_sync = true;
	ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &empty), -EIO);
	ck_assert_uint_eq(registry_directory_sync_calls, 1);
	ck_assert_int_eq(access(path, F_OK), 0);
	fail_registry_directory_sync = false;
	ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &empty), 0);
	ck_assert_uint_eq(registry_directory_sync_calls, 2);
	ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &empty), 0);
}
END_TEST

START_TEST(test_registry_short_write_completion_and_refusal)
{
	struct sb_registry_header before, after;
	char path[512], tmp[516];
	int fd;

	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/%s", state_dir,
				  SB_REGISTRY_FILE),
			 (int)sizeof(path));
	ck_assert_int_lt(snprintf(tmp, sizeof(tmp), "%s.tmp", path),
			 (int)sizeof(tmp));
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	fd = open(path, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, &before, sizeof(before)), sizeof(before));
	ck_assert_int_eq(close(fd), 0);

	registry_write_calls = 0;
	short_write_call = 1;
	interrupted_write_call = 2;
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_uint_eq(registry_write_calls, 3);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	interrupted_write_call = 0;

	for (unsigned int failure = 0; failure < 2; failure++) {
		registry_write_calls = 0;
		failed_write_call = failure ? 0 : 2;
		zero_write_call = failure ? 2 : 0;
		ck_assert_int_eq(sb_registry_save(state_dir), -EIO);
		ck_assert_int_eq(access(tmp, F_OK), -1);
		ck_assert_int_eq(errno, ENOENT);
		fd = open(path, O_RDONLY);
		ck_assert_int_ge(fd, 0);
		ck_assert_int_eq(read(fd, &after, sizeof(after)),
				 sizeof(after));
		ck_assert_int_eq(close(fd), 0);
		ck_assert_mem_eq(&after, &before, sizeof(after));
	}
}
END_TEST

START_TEST(test_client_rules_short_write_completion_and_refusal)
{
	struct super_block source = { 0 }, loaded = { 0 };
	struct sb_client_rule old_rule = { 0 }, next_rule = { 0 };
	char path[512], tmp[516];

	strncpy(old_rule.scr_match, "old", sizeof(old_rule.scr_match) - 1);
	strncpy(next_rule.scr_match, "next", sizeof(next_rule.scr_match) - 1);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/sb_42.clients",
				  state_dir),
			 (int)sizeof(path));
	ck_assert_int_lt(snprintf(tmp, sizeof(tmp), "%s.tmp", path),
			 (int)sizeof(tmp));
	super_block_set_client_rules(&source, &old_rule, 1);
	ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &source), 0);
	super_block_set_client_rules(&source, &next_rule, 1);
	registry_write_calls = 0;
	short_write_call = 2;
	interrupted_write_call = 3;
	ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &source), 0);
	ck_assert_uint_eq(registry_write_calls, 4);
	ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &loaded), 0);
	ck_assert_str_eq(loaded.sb_client_rules[0].scr_match, "next");
	interrupted_write_call = 0;
	super_block_set_client_rules(&source, &old_rule, 1);

	for (unsigned int failure = 0; failure < 2; failure++) {
		registry_write_calls = 0;
		failed_write_call = failure ? 0 : 3;
		zero_write_call = failure ? 3 : 0;
		ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &source),
				 -EIO);
		ck_assert_int_eq(access(tmp, F_OK), -1);
		ck_assert_int_eq(errno, ENOENT);
		ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &loaded),
				 0);
		ck_assert_str_eq(loaded.sb_client_rules[0].scr_match, "next");
	}
}
END_TEST

START_TEST(test_client_rules_load_requires_exact_file)
{
	struct super_block source = { 0 };
	struct super_block loaded = { 0 };
	struct sb_client_rule wanted = { 0 };
	struct sb_client_rule sentinel = { 0 };
	char path[512];
	const char extra = 'x';

	strncpy(wanted.scr_match, "wanted", sizeof(wanted.scr_match) - 1);
	strncpy(sentinel.scr_match, "sentinel", sizeof(sentinel.scr_match) - 1);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/sb_42.clients",
				  state_dir),
			 (int)sizeof(path));
	for (unsigned int n = 0; n <= 1; n++) {
		super_block_set_client_rules(&source, &wanted, n);
		ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &source),
				 0);
		int fd = open(path, O_RDWR);

		ck_assert_int_ge(fd, 0);
		off_t exact_size = lseek(fd, 0, SEEK_END);

		ck_assert_int_ge(exact_size, 0);
		ck_assert_int_eq(write(fd, &extra, sizeof(extra)),
				 sizeof(extra));
		ck_assert_int_eq(close(fd), 0);

		super_block_set_client_rules(&loaded, &sentinel, 1);
		ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &loaded),
				 -EINVAL);
		ck_assert_uint_eq(loaded.sb_nclient_rules, 1);
		ck_assert_str_eq(loaded.sb_client_rules[0].scr_match,
				 "sentinel");

		fd = open(path, O_RDWR);
		ck_assert_int_ge(fd, 0);
		ck_assert_int_eq(ftruncate(fd, exact_size), 0);
		ck_assert_int_eq(close(fd), 0);
		ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &loaded),
				 0);
		ck_assert_uint_eq(loaded.sb_nclient_rules, n);
		if (n)
			ck_assert_str_eq(loaded.sb_client_rules[0].scr_match,
					 "wanted");
	}
}
END_TEST

START_TEST(test_client_rules_flavor_count_is_exact)
{
	struct super_block source = { 0 }, loaded = { 0 };
	struct sb_registry_client_rule saved, changed;
	struct stat before, after;
	char path[512];
	int fd;

	source.sb_nclient_rules = 1;
	strncpy(source.sb_client_rules[0].scr_match, "*",
		sizeof(source.sb_client_rules[0].scr_match) - 1);
	source.sb_client_rules[0].scr_nflavors = SB_REGISTRY_MAX_FLAVORS;
	for (unsigned int i = 0; i < SB_REGISTRY_MAX_FLAVORS; i++)
		source.sb_client_rules[0].scr_flavors[i] = REFFS_AUTH_SYS;
	ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &source), 0);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/sb_42.clients",
				  state_dir),
			 (int)sizeof(path));
	ck_assert_int_eq(stat(path, &before), 0);
	source.sb_client_rules[0].scr_nflavors = SB_REGISTRY_MAX_FLAVORS + 1;
	ck_assert_int_eq(sb_client_rules_save(state_dir, 42, &source), -EINVAL);
	ck_assert_int_eq(stat(path, &after), 0);
	ck_assert_uint_eq(after.st_ino, before.st_ino);

	fd = open(path, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &saved, sizeof(saved), sizeof(uint32_t)),
			 sizeof(saved));
	changed = saved;
	changed.srcr_nflavors = SB_REGISTRY_MAX_FLAVORS + 1;
	ck_assert_int_eq(pwrite(fd, &changed, sizeof(changed),
				sizeof(uint32_t)),
			 sizeof(changed));
	loaded.sb_nclient_rules = 1;
	strncpy(loaded.sb_client_rules[0].scr_match, "prior",
		sizeof(loaded.sb_client_rules[0].scr_match) - 1);
	ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &loaded), -EINVAL);
	ck_assert_uint_eq(loaded.sb_nclient_rules, 1);
	ck_assert_str_eq(loaded.sb_client_rules[0].scr_match, "prior");
	ck_assert_int_eq(pwrite(fd, &saved, sizeof(saved), sizeof(uint32_t)),
			 sizeof(saved));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &loaded), 0);
	ck_assert_uint_eq(loaded.sb_client_rules[0].scr_nflavors,
			  SB_REGISTRY_MAX_FLAVORS);
	ck_assert_int_eq(loaded.sb_client_rules[0].scr_flavors[7],
			 REFFS_AUTH_SYS);
}
END_TEST

START_TEST(test_client_rules_persist_before_live_apply)
{
	struct super_block live = { 0 };
	struct super_block reloaded = { 0 };
	struct sb_client_rule old_rule = { 0 };
	struct sb_client_rule next_rule = { 0 };
	char path[512];

	strncpy(old_rule.scr_match, "old", sizeof(old_rule.scr_match) - 1);
	strncpy(next_rule.scr_match, "next", sizeof(next_rule.scr_match) - 1);
	super_block_set_client_rules(&live, &old_rule, 1);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/sb_42.clients",
				  state_dir),
			 (int)sizeof(path));

	fail_registry_directory_sync = true;
	ck_assert_int_eq(sb_client_rules_persist_and_apply(state_dir, 42, &live,
							   &next_rule, 1),
			 -EIO);
	ck_assert_str_eq(live.sb_client_rules[0].scr_match, "old");
	ck_assert_int_eq(access(path, F_OK), 0);

	fail_registry_directory_sync = false;
	ck_assert_int_eq(sb_client_rules_persist_and_apply(state_dir, 42, &live,
							   &next_rule, 1),
			 0);
	ck_assert_str_eq(live.sb_client_rules[0].scr_match, "next");
	ck_assert_int_eq(sb_client_rules_load(state_dir, 42, &reloaded), 0);
	ck_assert_str_eq(reloaded.sb_client_rules[0].scr_match, "next");
}
END_TEST

START_TEST(test_registry_propagates_client_rules_save_failure)
{
	struct sb_client_rule rule = { 0 };
	struct super_block *child;
	struct super_block loaded = { 0 };
	char path[512];

	ck_assert_int_eq(reffs_fs_mkdir("/rules_save_error", 0755), 0);
	child = super_block_alloc(33, (char *)"/rules_save_error",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/rules_save_error"), 0);
	strncpy(rule.scr_match, "*", sizeof(rule.scr_match) - 1);
	super_block_set_client_rules(child, &rule, 1);
	ck_assert_uint_eq(child->sb_nclient_rules, 1);
	ck_assert_uint_eq(registry_directory_sync_calls, 0);

	/* The registry sync succeeds; the .clients directory sync fails. */
	fail_directory_sync_on_call = 2;
	int save_rc = sb_registry_save(state_dir);

	ck_assert_msg(save_rc == -EIO, "save=%d sync_calls=%u rules=%u",
		      save_rc, registry_directory_sync_calls,
		      child->sb_nclient_rules);
	ck_assert_uint_eq(registry_directory_sync_calls, 2);
	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/sb_33.clients",
				  state_dir),
			 (int)sizeof(path));
	ck_assert_int_eq(access(path, F_OK), 0);

	fail_directory_sync_on_call = 0;
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	ck_assert_uint_eq(registry_directory_sync_calls, 4);
	ck_assert_int_eq(sb_client_rules_load(state_dir, 33, &loaded), 0);
	ck_assert_uint_eq(loaded.sb_nclient_rules, 1);
	ck_assert_str_eq(loaded.sb_client_rules[0].scr_match, "*");

	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	ck_assert_int_eq(reffs_fs_rmdir("/rules_save_error"), 0);
}
END_TEST

START_TEST(test_registry_saves_more_than_256_client_rule_files)
{
	enum { RULE_EXPORTS = 257 };
	struct super_block **children = calloc(RULE_EXPORTS, sizeof(*children));
	struct sb_client_rule rule = { 0 };
	char path[512];

	ck_assert_ptr_nonnull(children);
	strncpy(rule.scr_match, "*", sizeof(rule.scr_match) - 1);
	for (unsigned int i = 0; i < RULE_EXPORTS; i++) {
		children[i] = super_block_alloc(1000 + i,
						(char *)"/rule_snapshot",
						REFFS_STORAGE_RAM, NULL);
		ck_assert_ptr_nonnull(children[i]);
		super_block_set_client_rules(children[i], &rule, 1);
	}

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	for (unsigned int i = 0; i < RULE_EXPORTS; i++) {
		struct super_block loaded = { 0 };

		ck_assert_int_lt(snprintf(path, sizeof(path),
					  "%s/sb_%u.clients", state_dir,
					  1000 + i),
				 (int)sizeof(path));
		ck_assert_int_eq(access(path, F_OK), 0);
		ck_assert_int_eq(
			sb_client_rules_load(state_dir, 1000 + i, &loaded), 0);
		ck_assert_uint_eq(loaded.sb_nclient_rules, 1);
		ck_assert_str_eq(loaded.sb_client_rules[0].scr_match, "*");
	}
	for (unsigned int i = 0; i < RULE_EXPORTS; i++) {
		ck_assert_int_eq(super_block_destroy(children[i]), 0);
		super_block_put(children[i]);
	}
	free(children);
	rcu_barrier();
}
END_TEST

START_TEST(test_registry_refuses_client_rules_load_error)
{
	struct sb_client_rule rule = { 0 };
	struct super_block *child;

	ck_assert_int_eq(reffs_fs_mkdir("/rules_load_error", 0755), 0);
	child = super_block_alloc(32, (char *)"/rules_load_error",
				  REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/rules_load_error"), 0);
	strncpy(rule.scr_match, "*", sizeof(rule.scr_match) - 1);
	super_block_set_client_rules(child, &rule, 1);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	fail_client_rules_load = true;
	ck_assert_int_eq(sb_registry_load(state_dir), -EIO);
}
END_TEST

/*
 * Intent: load with no registry file returns -ENOENT (fresh start).
 */
START_TEST(test_registry_load_missing)
{
	ck_assert_int_eq(sb_registry_load(state_dir), -ENOENT);
}
END_TEST

START_TEST(test_registry_refuses_unusable_child_root_layout)
{
	struct super_block *child = super_block_alloc(
		31, (char *)"/failed_layout", REFFS_STORAGE_POSIX, state_dir);
	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	inode_sync_to_disk(child->sb_dirent->rd_inode);
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_release_dirents(child);
	super_block_put(child);
	rcu_barrier();

	char path[512];
	snprintf(path, sizeof(path), "%s/sb_31/ino_1.layouts", state_dir);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	ck_assert_int_ge(fd, 0);
	const char bad = 0x42;
	ck_assert_int_eq(write(fd, &bad, sizeof(bad)), sizeof(bad));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_lt(sb_registry_load(state_dir), 0);
	ck_assert_int_eq(access(path, F_OK), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Orphan detection                                                    */
/* ------------------------------------------------------------------ */

/*
 * Intent: create an sb_<id> directory without a registry entry.
 * sb_registry_detect_orphans should find it and return count=1.
 */
START_TEST(test_orphan_detection)
{
	/* Save an empty registry. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);

	/* Create an orphan directory. */
	char orphan_dir[512];

	snprintf(orphan_dir, sizeof(orphan_dir), "%s/sb_99", state_dir);
	ck_assert_int_eq(mkdir(orphan_dir, 0700), 0);

	/* Detect orphans. */
	int orphans = sb_registry_detect_orphans(state_dir);

	ck_assert_int_ge(orphans, 1);
}
END_TEST

/*
 * Intent: no orphans when all sb dirs match registry entries.
 */
START_TEST(test_no_orphans_when_clean)
{
	ck_assert_int_eq(reffs_fs_mkdir("/clean_a", 0755), 0);

	struct super_block *child = super_block_alloc(20, (char *)"/clean_a",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/clean_a"), 0);

	/* Save registry. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);

	/* Create the matching sb directory. */
	char sb_dir[512];

	snprintf(sb_dir, sizeof(sb_dir), "%s/sb_20", state_dir);
	mkdir(sb_dir, 0700);

	/* No orphans expected. */
	int orphans = sb_registry_detect_orphans(state_dir);

	ck_assert_int_eq(orphans, 0);

	/* Cleanup. */
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	ck_assert_int_eq(reffs_fs_rmdir("/clean_a"), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* UUID persistence                                                    */
/* ------------------------------------------------------------------ */

/*
 * Intent: UUID assigned at creation is preserved across save/load.
 */
START_TEST(test_registry_uuid_persisted)
{
	ck_assert_int_eq(reffs_fs_mkdir("/uuid_a", 0755), 0);

	struct super_block *child = super_block_alloc(10, (char *)"/uuid_a",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/uuid_a"), 0);

	/* Save the original UUID. */
	uuid_t original_uuid;

	uuid_copy(original_uuid, child->sb_uuid);

	/* Save, destroy, reload. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	struct super_block *reloaded = super_block_find(10);

	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(uuid_compare(reloaded->sb_uuid, original_uuid), 0);

	super_block_unmount(reloaded);
	super_block_destroy(reloaded);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/uuid_a"), 0);
}
END_TEST

/*
 * Intent: UUID is stable across TWO save/load cycles (catches
 * bugs where save re-generates instead of copying).
 */
START_TEST(test_registry_uuid_stable_across_restarts)
{
	ck_assert_int_eq(reffs_fs_mkdir("/uuid_b", 0755), 0);

	struct super_block *child = super_block_alloc(11, (char *)"/uuid_b",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/uuid_b"), 0);

	uuid_t original_uuid;

	uuid_copy(original_uuid, child->sb_uuid);

	/* Cycle 1: save, destroy, load. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	/* Cycle 2: save again, destroy, load again. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	child = super_block_find(11);
	ck_assert_ptr_nonnull(child);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	/* UUID must still match the original. */
	struct super_block *reloaded = super_block_find(11);

	ck_assert_ptr_nonnull(reloaded);
	ck_assert_int_eq(uuid_compare(reloaded->sb_uuid, original_uuid), 0);

	super_block_unmount(reloaded);
	super_block_destroy(reloaded);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/uuid_b"), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Per-export default_coding round-trip                                */
/*                                                                      */
/* Verify that the configured coding survives a restart.                 */
/* ------------------------------------------------------------------ */

/*
 * Intent: a non-trivial default_coding (RS 4+2) survives a
 * save/destroy/load cycle byte-for-byte.
 */
/*
 * super_block_set_default_coding is the admin boundary the probe op
 * lands on, and it enforced "non-PASSTHROUGH requires m > 0"
 * independently of the TOML parser.  REPLICATED is the one encoding
 * that legitimately carries m == 0, so the boundary has to admit it
 * or "mirrored:K+0" is unreachable however it is submitted.
 */
START_TEST(test_set_default_coding_replicated_accepted)
{
	ck_assert_int_eq(reffs_fs_mkdir("/coding_rep", 0755), 0);

	struct super_block *sb = super_block_alloc(24, (char *)"/coding_rep",
						   REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(sb);
	uuid_generate(sb->sb_uuid);

	struct reffs_coding_spec spec = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 3,
		.cs_m = 0,
	};

	ck_assert_int_eq(super_block_set_default_coding(sb, &spec), 0);
	ck_assert_int_eq(sb->sb_default_coding.cs_encoding_type,
			 REFFS_ENCODING_REPLICATED);
	ck_assert_uint_eq(sb->sb_default_coding.cs_k, 3);
	ck_assert_uint_eq(sb->sb_default_coding.cs_m, 0);

	super_block_destroy(sb);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

/*
 * Replication with parity shards or no copies is incoherent. One copy
 * remains REPLICATED when the administrator selects that encoding.
 */
START_TEST(test_set_default_coding_replicated_rejects_bad_shapes)
{
	ck_assert_int_eq(reffs_fs_mkdir("/coding_rep2", 0755), 0);

	struct super_block *sb = super_block_alloc(25, (char *)"/coding_rep2",
						   REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(sb);
	uuid_generate(sb->sb_uuid);

	struct reffs_coding_spec parity = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 3,
		.cs_m = 1,
	};
	ck_assert_int_eq(super_block_set_default_coding(sb, &parity), -EINVAL);

	struct reffs_coding_spec empty = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 0,
		.cs_m = 0,
	};
	ck_assert_int_eq(super_block_set_default_coding(sb, &empty), -EINVAL);

	/* Neither attempt may have disturbed the stored policy. */
	ck_assert(reffs_coding_spec_is_unset(&sb->sb_default_coding));

	super_block_destroy(sb);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_set_default_coding_single_copy_replicated)
{
	ck_assert_int_eq(reffs_fs_mkdir("/coding_rep_single", 0755), 0);
	struct super_block *sb = super_block_alloc(
		26, (char *)"/coding_rep_single", REFFS_STORAGE_RAM, NULL);
	struct reffs_coding_spec single = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 1,
		.cs_m = 0,
	};

	ck_assert_ptr_nonnull(sb);
	uuid_generate(sb->sb_uuid);
	ck_assert_int_eq(super_block_set_default_coding(sb, &single), 0);
	ck_assert_uint_eq(sb->sb_default_coding.cs_encoding_type,
			  REFFS_ENCODING_REPLICATED);
	ck_assert_uint_eq(sb->sb_default_coding.cs_k, 1);
	super_block_destroy(sb);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_set_default_coding_xor_parity_shape)
{
	struct super_block *sb;
	struct reffs_coding_spec valid = {
		.cs_encoding_type = REFFS_ENCODING_XOR_PARITY,
		.cs_k = 1,
		.cs_m = 1,
	};
	struct reffs_coding_spec invalid = {
		.cs_encoding_type = REFFS_ENCODING_XOR_PARITY,
		.cs_k = 3,
		.cs_m = 2,
	};

	ck_assert_int_eq(reffs_fs_mkdir("/coding_xor", 0755), 0);
	sb = super_block_alloc(27, (char *)"/coding_xor", REFFS_STORAGE_RAM,
			       NULL);
	ck_assert_ptr_nonnull(sb);
	uuid_generate(sb->sb_uuid);
	ck_assert_int_eq(super_block_set_default_coding(sb, &valid), 0);
	ck_assert_int_eq(super_block_set_default_coding(sb, &invalid), -EINVAL);
	ck_assert_uint_eq(sb->sb_default_coding.cs_encoding_type,
			  REFFS_ENCODING_XOR_PARITY);
	ck_assert_uint_eq(sb->sb_default_coding.cs_k, 1);
	ck_assert_uint_eq(sb->sb_default_coding.cs_m, 1);
	super_block_destroy(sb);
	super_block_release_dirents(sb);
	super_block_put(sb);
}
END_TEST

START_TEST(test_registry_default_coding_persisted)
{
	ck_assert_int_eq(reffs_fs_mkdir("/coding_a", 0755), 0);

	struct super_block *child = super_block_alloc(20, (char *)"/coding_a",
						      REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);

	struct reffs_coding_spec spec = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 4,
		.cs_m = 2,
	};
	ck_assert_int_eq(super_block_set_default_coding(child, &spec), 0);

	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/coding_a"), 0);

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	struct super_block *reloaded = super_block_find(20);
	ck_assert_ptr_nonnull(reloaded);

	ck_assert_int_eq(reloaded->sb_default_coding.cs_encoding_type,
			 REFFS_ENCODING_RS_VANDERMONDE);
	ck_assert_uint_eq(reloaded->sb_default_coding.cs_k, 4);
	ck_assert_uint_eq(reloaded->sb_default_coding.cs_m, 2);

	super_block_unmount(reloaded);
	super_block_destroy(reloaded);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/coding_a"), 0);
}
END_TEST

/*
 * Intent: a sb with no default_coding (legacy entry
 * shape) loads as reffs_coding_spec_is_unset() == true.  The test
 * also asserts that the on-disk record version remains unchanged.
 */
START_TEST(test_registry_default_coding_absent_legacy)
{
	ck_assert_int_eq(reffs_fs_mkdir("/coding_b", 0755), 0);

	struct super_block *child = super_block_alloc(21, (char *)"/coding_b",
						      REFFS_STORAGE_RAM, NULL);
	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);
	/* Leave default_coding unset to exercise the legacy path. */

	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/coding_b"), 0);

	ck_assert_int_eq(sb_registry_save(state_dir), 0);
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	/* Read raw header bytes to verify srh_version stayed at 1. */
	char registry_path[256];
	snprintf(registry_path, sizeof(registry_path), "%s/%s", state_dir,
		 SB_REGISTRY_FILE);
	FILE *fp = fopen(registry_path, "rb");
	ck_assert_ptr_nonnull(fp);
	struct sb_registry_header hdr;
	ck_assert_int_eq(fread(&hdr, sizeof(hdr), 1, fp), 1);
	fclose(fp);
	ck_assert_uint_eq(hdr.srh_magic, SB_REGISTRY_MAGIC);
	ck_assert_uint_eq(hdr.srh_version, 1);

	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	struct super_block *reloaded = super_block_find(21);
	ck_assert_ptr_nonnull(reloaded);
	ck_assert(reffs_coding_spec_is_unset(&reloaded->sb_default_coding));

	super_block_unmount(reloaded);
	super_block_destroy(reloaded);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/coding_b"), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Persistent ID counter                                               */
/* ------------------------------------------------------------------ */

/*
 * Intent: alloc_id returns monotonically increasing IDs.
 */
START_TEST(test_alloc_id_monotonic)
{
	uint64_t id1 = sb_registry_alloc_id(state_dir);
	uint64_t id2 = sb_registry_alloc_id(state_dir);
	uint64_t id3 = sb_registry_alloc_id(state_dir);

	ck_assert_uint_ge(id1, SB_REGISTRY_FIRST_ID);
	ck_assert_uint_gt(id2, id1);
	ck_assert_uint_gt(id3, id2);
}
END_TEST

static void *allocate_persistent_id(void *arg)
{
	uint64_t *id = arg;

	*id = sb_registry_alloc_id(state_dir);
	return NULL;
}

START_TEST(test_alloc_id_concurrent_unique_and_persistent)
{
	pthread_t threads[16];
	uint64_t ids[16] = { 0 };
	uint64_t highest = 0;

	for (size_t i = 0; i < 16; i++)
		ck_assert_int_eq(pthread_create(&threads[i], NULL,
						allocate_persistent_id,
						&ids[i]),
				 0);
	for (size_t i = 0; i < 16; i++)
		ck_assert_int_eq(pthread_join(threads[i], NULL), 0);
	for (size_t i = 0; i < 16; i++) {
		ck_assert_uint_ne(ids[i], 0);
		if (ids[i] > highest)
			highest = ids[i];
		for (size_t j = 0; j < i; j++)
			ck_assert_uint_ne(ids[i], ids[j]);
	}
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	ck_assert_uint_gt(sb_registry_alloc_id(NULL), highest);
}
END_TEST

struct concurrent_save_result {
	int result;
	bool second;
};

static void *save_registry_in_thread(void *arg)
{
	struct concurrent_save_result *result = arg;

	if (result->second) {
		pthread_mutex_lock(&save_gate_mutex);
		second_save_attempting = true;
		pthread_cond_broadcast(&save_gate_cond);
		pthread_mutex_unlock(&save_gate_mutex);
	}
	result->result = sb_registry_save(state_dir);
	return NULL;
}

START_TEST(test_registry_concurrent_save_does_not_clobber_temp)
{
	pthread_t first, second;
	struct concurrent_save_result first_result = { 0 };
	struct concurrent_save_result second_result = { .second = true };
	struct timespec deadline;
	int wait_result = 0;
	unsigned int entries_before_release;

	pause_first_save = true;
	fail_directory_sync_on_call = 1;
	ck_assert_int_eq(pthread_create(&first, NULL, save_registry_in_thread,
					&first_result),
			 0);
	pthread_mutex_lock(&save_gate_mutex);
	while (save_gate_entries == 0)
		pthread_cond_wait(&save_gate_cond, &save_gate_mutex);
	pthread_mutex_unlock(&save_gate_mutex);
	ck_assert_int_eq(pthread_create(&second, NULL, save_registry_in_thread,
					&second_result),
			 0);
	pthread_mutex_lock(&save_gate_mutex);
	while (!second_save_attempting)
		pthread_cond_wait(&save_gate_cond, &save_gate_mutex);
	clock_gettime(CLOCK_REALTIME, &deadline);
	deadline.tv_nsec += 100000000;
	if (deadline.tv_nsec >= 1000000000) {
		deadline.tv_sec++;
		deadline.tv_nsec -= 1000000000;
	}
	while (save_gate_entries == 1 && wait_result == 0)
		wait_result = pthread_cond_timedwait(
			&save_gate_cond, &save_gate_mutex, &deadline);
	entries_before_release = save_gate_entries;
	release_first_save = true;
	pthread_cond_broadcast(&save_gate_cond);
	pthread_mutex_unlock(&save_gate_mutex);
	ck_assert_int_eq(pthread_join(first, NULL), 0);
	ck_assert_int_eq(pthread_join(second, NULL), 0);
	ck_assert_uint_eq(entries_before_release, 1);
	ck_assert_uint_eq(save_gate_entries, 2);
	ck_assert_int_eq(first_result.result, -EIO);
	ck_assert_int_eq(second_result.result, 0);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
}
END_TEST

START_TEST(test_alloc_id_refuses_failed_persistent_save)
{
	uint64_t before = sb_registry_alloc_id(NULL);
	uint64_t after;

	fail_registry_directory_sync = true;
	ck_assert_uint_eq(sb_registry_alloc_id(state_dir), 0);
	ck_assert_uint_eq(registry_directory_sync_calls, 1);
	fail_registry_directory_sync = false;
	after = sb_registry_alloc_id(state_dir);
	ck_assert_uint_eq(after, before + 2);
	ck_assert_uint_eq(registry_directory_sync_calls, 2);
	ck_assert_int_eq(sb_registry_load(state_dir), 0);
	ck_assert_uint_eq(sb_registry_alloc_id(NULL), after + 1);
}
END_TEST

/*
 * Intent: alloc_id counter survives save/load cycle.
 */
START_TEST(test_alloc_id_persists_across_restart)
{
	uint64_t id1 = sb_registry_alloc_id(state_dir);

	/* sb_registry_alloc_id already calls save internally. */
	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	uint64_t id2 = sb_registry_alloc_id(state_dir);

	ck_assert_uint_gt(id2, id1);
}
END_TEST

/*
 * Intent: a destroyed sb's id is never reused.
 */
START_TEST(test_alloc_id_never_reuses)
{
	ck_assert_int_eq(reffs_fs_mkdir("/reuse", 0755), 0);

	uint64_t id1 = sb_registry_alloc_id(state_dir);
	struct super_block *child = super_block_alloc(id1, (char *)"/reuse",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/reuse"), 0);

	/* Destroy the sb. */
	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	/* Next alloc must return a HIGHER id. */
	uint64_t id2 = sb_registry_alloc_id(state_dir);

	ck_assert_uint_gt(id2, id1);

	ck_assert_int_eq(reffs_fs_rmdir("/reuse"), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Client rules persistence                                            */
/* ------------------------------------------------------------------ */

/*
 * Intent: set 3 client rules on a superblock, save, destroy, reload,
 * and verify all rule fields match (match string, rw, squash, flavors).
 */
START_TEST(test_client_rules_persisted)
{
	ck_assert_int_eq(reffs_fs_mkdir("/clirules", 0755), 0);

	struct super_block *child = super_block_alloc(20, (char *)"/clirules",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/clirules"), 0);

	/* Build 3 test rules. */
	struct sb_client_rule rules[3];

	memset(rules, 0, sizeof(rules));

	strncpy(rules[0].scr_match, "10.0.0.1", SB_CLIENT_MATCH_MAX - 1);
	rules[0].scr_rw = true;
	rules[0].scr_root_squash = true;
	rules[0].scr_all_squash = false;
	rules[0].scr_flavors[0] = REFFS_AUTH_KRB5;
	rules[0].scr_nflavors = 1;

	strncpy(rules[1].scr_match, "192.168.0.0/16", SB_CLIENT_MATCH_MAX - 1);
	rules[1].scr_rw = false;
	rules[1].scr_root_squash = true;
	rules[1].scr_all_squash = false;
	rules[1].scr_flavors[0] = REFFS_AUTH_SYS;
	rules[1].scr_nflavors = 1;

	strncpy(rules[2].scr_match, "*", SB_CLIENT_MATCH_MAX - 1);
	rules[2].scr_rw = true;
	rules[2].scr_root_squash = false;
	rules[2].scr_all_squash = true;
	rules[2].scr_flavors[0] = REFFS_AUTH_SYS;
	rules[2].scr_flavors[1] = REFFS_AUTH_KRB5P;
	rules[2].scr_nflavors = 2;

	super_block_set_client_rules(child, rules, 3);
	ck_assert_uint_eq(child->sb_nclient_rules, 3);

	/* Save registry + client rules. */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);

	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	/* Load and verify. */
	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	struct super_block *reloaded = super_block_find(20);

	ck_assert_ptr_nonnull(reloaded);
	ck_assert_uint_eq(reloaded->sb_nclient_rules, 3);

	/* Rule 0: exact host */
	ck_assert_str_eq(reloaded->sb_client_rules[0].scr_match, "10.0.0.1");
	ck_assert(reloaded->sb_client_rules[0].scr_rw);
	ck_assert(reloaded->sb_client_rules[0].scr_root_squash);
	ck_assert(!reloaded->sb_client_rules[0].scr_all_squash);
	ck_assert_uint_eq(reloaded->sb_client_rules[0].scr_nflavors, 1);
	ck_assert_int_eq((int)reloaded->sb_client_rules[0].scr_flavors[0],
			 (int)REFFS_AUTH_KRB5);

	/* Rule 1: CIDR, read-only */
	ck_assert_str_eq(reloaded->sb_client_rules[1].scr_match,
			 "192.168.0.0/16");
	ck_assert(!reloaded->sb_client_rules[1].scr_rw);
	ck_assert(reloaded->sb_client_rules[1].scr_root_squash);

	/* Rule 2: wildcard, all_squash, two flavors */
	ck_assert_str_eq(reloaded->sb_client_rules[2].scr_match, "*");
	ck_assert(!reloaded->sb_client_rules[2].scr_root_squash);
	ck_assert(reloaded->sb_client_rules[2].scr_all_squash);
	ck_assert_uint_eq(reloaded->sb_client_rules[2].scr_nflavors, 2);

	super_block_unmount(reloaded);
	super_block_destroy(reloaded);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/clirules"), 0);
}
END_TEST

/*
 * Intent: loading an sb with no .clients file leaves nclient_rules == 0
 * (absent file = no rules configured).
 */
START_TEST(test_client_rules_absent_no_access)
{
	ck_assert_int_eq(reffs_fs_mkdir("/norules", 0755), 0);

	struct super_block *child = super_block_alloc(21, (char *)"/norules",
						      REFFS_STORAGE_RAM, NULL);

	ck_assert_ptr_nonnull(child);
	uuid_generate(child->sb_uuid);
	ck_assert_int_eq(super_block_dirent_create(child, NULL,
						   reffs_life_action_birth),
			 0);
	ck_assert_int_eq(super_block_mount(child, "/norules"), 0);

	/* Save with no rules set (no .clients file written). */
	ck_assert_int_eq(sb_registry_save(state_dir), 0);

	super_block_unmount(child);
	super_block_destroy(child);
	super_block_release_dirents(child);
	super_block_put(child);

	/* Verify no .clients file was written. */
	char clients_path[256];

	snprintf(clients_path, sizeof(clients_path), "%s/sb_21.clients",
		 state_dir);
	ck_assert_int_ne(access(clients_path, F_OK), 0);

	/* Load and verify nclient_rules == 0 (absent file = no rules). */
	ck_assert_int_eq(sb_registry_load(state_dir), 0);

	struct super_block *reloaded = super_block_find(21);

	ck_assert_ptr_nonnull(reloaded);
	ck_assert_uint_eq(reloaded->sb_nclient_rules, 0);

	super_block_unmount(reloaded);
	super_block_destroy(reloaded);
	super_block_release_dirents(reloaded);
	super_block_put(reloaded);
	ck_assert_int_eq(reffs_fs_rmdir("/norules"), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

static Suite *sb_persistence_suite(void)
{
	Suite *s = suite_create("sb_persistence");
	TCase *tc;

	tc = tcase_create("registry");
	tcase_add_checked_fixture(tc, persist_setup, persist_teardown);
	tcase_add_test(tc, test_registry_persist_load);
	tcase_add_test(tc, test_registry_counter_covers_saved_native_ids);
	tcase_add_test(tc, test_registry_refuses_duplicate_saved_native_ids);
	tcase_add_test(tc, test_registry_refuses_reserved_saved_native_ids);
	tcase_add_test(tc, test_registry_refuses_unbounded_saved_paths);
	tcase_add_test(tc,
		       test_registry_refuses_live_native_identity_collision);
	tcase_add_test(tc, test_registry_refuses_unrepresentable_array_counts);
	tcase_add_test(tc, test_registry_save_refuses_truncated_paths);
	tcase_add_test(tc, test_registry_preflights_saved_state_and_storage);
	tcase_add_test(tc, test_registry_save_refuses_reserved_native_ids);
	tcase_add_test(tc, test_registry_preflights_layout_policy);
	tcase_add_test(tc,
		       test_registry_save_refuses_duplicate_live_native_ids);
	tcase_add_test(tc, test_registry_ignores_proxy_id_overlap);
	tcase_add_test(tc, test_registry_empty_round_trip);
	tcase_add_test(tc, test_registry_v1_writer_preserves_newer_version);
	tcase_add_test(tc,
		       test_registry_refuses_growth_between_snapshot_passes);
	tcase_add_test(tc, test_registry_empty_file_refuses_trailing_bytes);
	tcase_add_test(tc, test_registry_entries_refuse_trailing_bytes);
	tcase_add_test(tc, test_registry_post_rename_sync_failure);
	tcase_add_test(tc, test_registry_concurrent_save_does_not_clobber_temp);
	tcase_add_test(tc, test_client_rules_post_rename_sync_failure);
	tcase_add_test(tc, test_registry_short_write_completion_and_refusal);
	tcase_add_test(tc,
		       test_client_rules_short_write_completion_and_refusal);
	tcase_add_test(tc, test_client_rules_load_requires_exact_file);
	tcase_add_test(tc, test_client_rules_flavor_count_is_exact);
	tcase_add_test(tc, test_client_rules_persist_before_live_apply);
	tcase_add_test(tc, test_registry_propagates_client_rules_save_failure);
	tcase_add_test(tc, test_registry_saves_more_than_256_client_rule_files);
	tcase_add_test(tc, test_registry_refuses_client_rules_load_error);
	tcase_add_test(tc, test_registry_load_missing);
	tcase_add_test(tc, test_registry_refuses_unusable_child_root_layout);
	suite_add_tcase(s, tc);

	tc = tcase_create("orphan");
	tcase_add_checked_fixture(tc, persist_setup, persist_teardown);
	tcase_add_test(tc, test_orphan_detection);
	tcase_add_test(tc, test_no_orphans_when_clean);
	suite_add_tcase(s, tc);

	tc = tcase_create("uuid");
	tcase_add_checked_fixture(tc, persist_setup, persist_teardown);
	tcase_add_test(tc, test_registry_uuid_persisted);
	tcase_add_test(tc, test_registry_uuid_stable_across_restarts);
	suite_add_tcase(s, tc);

	tc = tcase_create("default_coding");
	tcase_add_checked_fixture(tc, persist_setup, persist_teardown);
	tcase_add_test(tc, test_registry_default_coding_persisted);
	tcase_add_test(tc, test_registry_default_coding_absent_legacy);
	tcase_add_test(tc, test_set_default_coding_replicated_accepted);
	tcase_add_test(tc, test_set_default_coding_single_copy_replicated);
	tcase_add_test(tc, test_set_default_coding_xor_parity_shape);
	tcase_add_test(tc,
		       test_set_default_coding_replicated_rejects_bad_shapes);
	suite_add_tcase(s, tc);

	tc = tcase_create("alloc_id");
	tcase_add_checked_fixture(tc, persist_setup, persist_teardown);
	tcase_add_test(tc, test_alloc_id_monotonic);
	tcase_add_test(tc, test_alloc_id_concurrent_unique_and_persistent);
	tcase_add_test(tc, test_alloc_id_refuses_failed_persistent_save);
	tcase_add_test(tc, test_alloc_id_persists_across_restart);
	tcase_add_test(tc, test_alloc_id_never_reuses);
	suite_add_tcase(s, tc);

	tc = tcase_create("client_rules");
	tcase_add_checked_fixture(tc, persist_setup, persist_teardown);
	tcase_add_test(tc, test_client_rules_persisted);
	tcase_add_test(tc, test_client_rules_absent_no_access);
	suite_add_tcase(s, tc);

	return s;
}

int main(void)
{
	int nfailed;
	Suite *s = sb_persistence_suite();
	SRunner *sr = srunner_create(s);

	srunner_run_all(sr, CK_NORMAL);
	nfailed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return nfailed ? 1 : 0;
}
