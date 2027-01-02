/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

/*
 * Server state persistence verification tests (WI-1.4 + WI-1.5).
 *
 * Verifies that boot_seq, UUID, slot_next, and export registry
 * all survive server restart correctly.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdatomic.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include <check.h>

#include "reffs/server.h"
#include "reffs/server_persist.h"
#include "reffs/v4_native_binding.h"
#include "reffs/log.h"

static char state_dir[] = "/tmp/reffs-srvpersist-XXXXXX";
static int (*original_state_save)(void *,
				  const struct server_persistent_state *);
static bool fail_one_state_save;
static bool fail_one_directory_sync;
static bool short_record_read;
static bool interrupted_record_read;
static bool interrupted_eof_read;
static bool short_record_write;
static bool interrupted_record_write;
static bool zero_record_write;
static bool fail_record_write;

ssize_t reffs_server_persist_read_record(int fd, void *buf, size_t len)
{
	if (interrupted_record_read) {
		interrupted_record_read = false;
		errno = EINTR;
		return -1;
	}
	if (short_record_read && len > 1) {
		short_record_read = false;
		return read(fd, buf, len / 2);
	}
	if (interrupted_eof_read && len == 1) {
		interrupted_eof_read = false;
		errno = EINTR;
		return -1;
	}
	return read(fd, buf, len);
}

ssize_t reffs_server_persist_write_record(int fd, const void *buf, size_t len)
{
	if (interrupted_record_write) {
		interrupted_record_write = false;
		errno = EINTR;
		return -1;
	}
	if (short_record_write && len > 1) {
		short_record_write = false;
		return write(fd, buf, len / 2);
	}
	if (zero_record_write) {
		zero_record_write = false;
		return 0;
	}
	if (fail_record_write) {
		fail_record_write = false;
		errno = EIO;
		return -1;
	}
	return write(fd, buf, len);
}

int reffs_server_persist_sync_directory(int dirfd)
{
	if (fail_one_directory_sync) {
		fail_one_directory_sync = false;
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static int test_state_save(void *ctx,
			   const struct server_persistent_state *state)
{
	if (fail_one_state_save) {
		fail_one_state_save = false;
		return -EIO;
	}
	return original_state_save(ctx, state);
}

static void sp_setup(void)
{
	ck_assert_ptr_nonnull(mkdtemp(state_dir));
}

static void sp_teardown(void)
{
	char cmd[512];

	snprintf(cmd, sizeof(cmd), "rm -rf %s", state_dir);
	system(cmd);
	strcpy(state_dir, "/tmp/reffs-srvpersist-XXXXXX");
}

/* ------------------------------------------------------------------ */
/* boot_seq monotonically increases                                    */
/* ------------------------------------------------------------------ */

START_TEST(test_boot_seq_increases)
{
	struct server_state *ss1 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss1);

	uint16_t seq1 = ss1->ss_persist.sps_boot_seq;
	server_state_fini(ss1);

	struct server_state *ss2 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss2);

	uint16_t seq2 = ss2->ss_persist.sps_boot_seq;
	ck_assert_uint_gt(seq2, seq1);
	server_state_fini(ss2);

	struct server_state *ss3 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss3);

	uint16_t seq3 = ss3->ss_persist.sps_boot_seq;
	ck_assert_uint_gt(seq3, seq2);
	server_state_fini(ss3);
}
END_TEST

START_TEST(test_v4_marker_refuses_before_boot_state_change)
{
	struct server_persistent_state saved, after;
	struct server_state *ss;
	int dirfd, marker_fd;

	ss = server_state_init(state_dir, 2049, reffs_text_case_sensitive,
			       REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	dirfd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(dirfd, 0);
	marker_fd = openat(dirfd, REFFS_V4_NATIVE_BINDING_NAME,
			   O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
	ck_assert_int_ge(marker_fd, 0);
	ck_assert_int_eq(close(marker_fd), 0);
	ck_assert_ptr_null(server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM));
	ck_assert_int_eq(server_persist_load(state_dir, &after), 0);
	ck_assert_mem_eq(&after, &saved, sizeof(saved));
	ck_assert_int_eq(unlinkat(dirfd, REFFS_V4_NATIVE_BINDING_NAME, 0), 0);
	ck_assert_int_eq(
		symlinkat("absent", dirfd, REFFS_V4_NATIVE_BINDING_NAME), 0);
	ck_assert_ptr_null(server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM));
	ck_assert_int_eq(server_persist_load(state_dir, &after), 0);
	ck_assert_mem_eq(&after, &saved, sizeof(saved));
	ck_assert_int_eq(unlinkat(dirfd, REFFS_V4_NATIVE_BINDING_NAME, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ss = server_state_init(state_dir, 2049, reffs_text_case_sensitive,
			       REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss);
	ck_assert_uint_eq(ss->ss_persist.sps_boot_seq, saved.sps_boot_seq + 1);
	server_state_fini(ss);
}
END_TEST

START_TEST(test_v4_marker_refuses_direct_server_state_save)
{
	struct server_persistent_state saved, changed, after;
	struct server_state *ss;
	int dirfd, marker_fd;

	ss = server_state_init(state_dir, 2049, reffs_text_case_sensitive,
			       REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	changed = saved;
	changed.sps_boot_seq++;
	dirfd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(dirfd, 0);
	marker_fd = openat(dirfd, REFFS_V4_NATIVE_BINDING_NAME,
			   O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
	ck_assert_int_ge(marker_fd, 0);
	ck_assert_int_eq(close(marker_fd), 0);
	ck_assert_int_eq(server_persist_save(state_dir, &changed), -EOPNOTSUPP);
	ck_assert_int_eq(server_persist_load(state_dir, &after), 0);
	ck_assert_mem_eq(&after, &saved, sizeof(saved));
	ck_assert_int_eq(unlinkat(dirfd, REFFS_V4_NATIVE_BINDING_NAME, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(server_persist_save(state_dir, &changed), 0);
	ck_assert_int_eq(server_persist_load(state_dir, &after), 0);
	ck_assert_mem_eq(&after, &changed, sizeof(changed));
}
END_TEST

START_TEST(test_boot_seq_exhaustion_preserves_persisted_identity)
{
	struct server_persistent_state saved, after;
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);

	ck_assert_ptr_nonnull(ss);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	saved.sps_boot_seq = UINT16_MAX - 1;
	ck_assert_int_eq(server_persist_save(state_dir, &saved), 0);

	ss = server_state_init(state_dir, 2049, reffs_text_case_sensitive,
			       REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss);
	ck_assert_uint_eq(ss->ss_persist.sps_boot_seq, UINT16_MAX);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_boot_seq, UINT16_MAX);

	ck_assert_ptr_null(server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM));
	ck_assert_ptr_null(server_state_find());
	ck_assert_int_eq(server_persist_load(state_dir, &after), 0);
	ck_assert_mem_eq(&after, &saved, sizeof(saved));
}
END_TEST

START_TEST(test_server_record_exact_read_and_unchanged_refusals)
{
	struct server_persistent_state saved, readback, sentinel;
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	char path[256];
	int fd;

	ck_assert_ptr_nonnull(ss);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	short_record_read = true;
	interrupted_record_read = true;
	interrupted_eof_read = true;
	ck_assert_int_eq(server_persist_load(state_dir, &readback), 0);
	ck_assert(!short_record_read);
	ck_assert(!interrupted_record_read);
	ck_assert(!interrupted_eof_read);
	ck_assert_mem_eq(&readback, &saved, sizeof(saved));

	ck_assert_int_lt(snprintf(path, sizeof(path), "%s/server_state",
				  state_dir),
			 (int)sizeof(path));
	fd = open(path, O_WRONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(ftruncate(fd, sizeof(saved) - 1), 0);
	ck_assert_int_eq(close(fd), 0);
	memset(&sentinel, 0xa5, sizeof(sentinel));
	readback = sentinel;
	ck_assert_int_eq(server_persist_load(state_dir, &readback), -EINVAL);
	ck_assert_mem_eq(&readback, &sentinel, sizeof(sentinel));

	ck_assert_int_eq(server_persist_save(state_dir, &saved), 0);
	fd = open(path, O_WRONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(ftruncate(fd, sizeof(saved) + 1), 0);
	ck_assert_int_eq(close(fd), 0);
	readback = sentinel;
	ck_assert_int_eq(server_persist_load(state_dir, &readback), -EINVAL);
	ck_assert_mem_eq(&readback, &sentinel, sizeof(sentinel));
	ck_assert_int_eq(server_persist_save(state_dir, &saved), 0);
	ck_assert_int_eq(unlink(path), 0);
	ck_assert_int_eq(mkfifo(path, 0600), 0);
	readback = sentinel;
	ck_assert_int_eq(server_persist_load(state_dir, &readback), -EINVAL);
	ck_assert_mem_eq(&readback, &sentinel, sizeof(sentinel));
	ck_assert_int_eq(unlink(path), 0);
	ck_assert_int_eq(server_persist_save(state_dir, &saved), 0);
}
END_TEST

START_TEST(test_server_record_exact_write_and_unchanged_refusals)
{
	struct server_persistent_state saved, readback;
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);

	ck_assert_ptr_nonnull(ss);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	saved.sps_slot_next = 17;
	interrupted_record_write = true;
	short_record_write = true;
	ck_assert_int_eq(server_persist_save(state_dir, &saved), 0);
	ck_assert(!interrupted_record_write);
	ck_assert(!short_record_write);
	ck_assert_int_eq(server_persist_load(state_dir, &readback), 0);
	ck_assert_mem_eq(&readback, &saved, sizeof(saved));

	readback.sps_slot_next = 18;
	zero_record_write = true;
	ck_assert_int_eq(server_persist_save(state_dir, &readback), -EIO);
	ck_assert(!zero_record_write);
	ck_assert_int_eq(server_persist_load(state_dir, &readback), 0);
	ck_assert_mem_eq(&readback, &saved, sizeof(saved));

	readback.sps_slot_next = 19;
	short_record_write = true;
	fail_record_write = true;
	ck_assert_int_eq(server_persist_save(state_dir, &readback), -EIO);
	ck_assert(!short_record_write);
	ck_assert(!fail_record_write);
	ck_assert_int_eq(server_persist_load(state_dir, &readback), 0);
	ck_assert_mem_eq(&readback, &saved, sizeof(saved));
}
END_TEST

START_TEST(test_client_slot_exhaustion_preserves_sentinel)
{
	struct server_persistent_state saved;
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);

	ck_assert_ptr_nonnull(ss);
	ss->ss_persist.sps_slot_next = UINT32_MAX - 1;
	ck_assert_int_eq(ss->ss_persist_ops->server_state_save(
				 ss->ss_persist_ctx, &ss->ss_persist),
			 0);
	ck_assert_uint_eq(server_alloc_client_slot(ss), UINT32_MAX - 1);
	ck_assert_uint_eq(server_alloc_client_slot(ss), UINT32_MAX);
	ck_assert_uint_eq(ss->ss_persist.sps_slot_next, UINT32_MAX);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_slot_next, UINT32_MAX);

	ss = server_state_init(state_dir, 2049, reffs_text_case_sensitive,
			       REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss);
	ck_assert_uint_eq(server_alloc_client_slot(ss), UINT32_MAX);
	ck_assert_uint_eq(ss->ss_persist.sps_slot_next, UINT32_MAX);
	server_state_fini(ss);
}
END_TEST

START_TEST(test_failed_slot_save_consumes_slot)
{
	struct server_persistent_state saved;
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	const struct persist_ops *original_ops;
	struct persist_ops wrapped;

	ck_assert_ptr_nonnull(ss);
	original_ops = ss->ss_persist_ops;
	wrapped = *original_ops;
	original_state_save = original_ops->server_state_save;
	wrapped.server_state_save = test_state_save;
	ss->ss_persist_ops = &wrapped;
	fail_one_state_save = true;
	ck_assert_uint_eq(server_alloc_client_slot(ss), UINT32_MAX);
	ck_assert(!fail_one_state_save);
	ck_assert_uint_eq(server_alloc_client_slot(ss), 2);
	ss->ss_persist_ops = original_ops;
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_slot_next, 3);

	ss = server_state_init(state_dir, 2049, reffs_text_case_sensitive,
			       REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss);
	ck_assert_uint_eq(server_alloc_client_slot(ss), 3);
	server_state_fini(ss);
}
END_TEST

START_TEST(test_uncertain_postrename_sync_consumes_slot)
{
	struct server_persistent_state saved;
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);

	ck_assert_ptr_nonnull(ss);
	fail_one_directory_sync = true;
	ck_assert_uint_eq(server_alloc_client_slot(ss), UINT32_MAX);
	ck_assert(!fail_one_directory_sync);
	ck_assert_uint_eq(server_alloc_client_slot(ss), 2);
	server_state_fini(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_slot_next, 3);
}
END_TEST

struct slot_worker {
	struct server_state *ss;
	uint32_t slot;
};

static void *claim_slot(void *opaque)
{
	struct slot_worker *worker = opaque;

	worker->slot = server_alloc_client_slot(worker->ss);
	return NULL;
}

START_TEST(test_concurrent_client_slots_persist_in_order)
{
	enum { WORKERS = 12 };
	struct slot_worker workers[WORKERS] = { 0 };
	struct server_persistent_state saved;
	pthread_t threads[WORKERS];
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);

	ck_assert_ptr_nonnull(ss);
	for (size_t i = 0; i < WORKERS; i++) {
		workers[i].ss = ss;
		ck_assert_int_eq(pthread_create(&threads[i], NULL, claim_slot,
						&workers[i]),
				 0);
	}
	for (size_t i = 0; i < WORKERS; i++)
		ck_assert_int_eq(pthread_join(threads[i], NULL), 0);
	for (size_t i = 0; i < WORKERS; i++) {
		ck_assert_uint_ne(workers[i].slot, UINT32_MAX);
		for (size_t j = 0; j < i; j++)
			ck_assert_uint_ne(workers[i].slot, workers[j].slot);
	}
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_slot_next, WORKERS + 1);
	server_state_fini(ss);
}
END_TEST

/* ------------------------------------------------------------------ */
/* UUID preserved across restart                                       */
/* ------------------------------------------------------------------ */

START_TEST(test_uuid_preserved)
{
	struct server_state *ss1 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss1);

	uuid_t uuid1;
	uuid_copy(uuid1, ss1->ss_persist.sps_uuid);
	ck_assert(!uuid_is_null(uuid1));

	server_state_fini(ss1);

	struct server_state *ss2 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss2);

	ck_assert_int_eq(uuid_compare(uuid1, ss2->ss_persist.sps_uuid), 0);
	server_state_fini(ss2);
}
END_TEST

/* ------------------------------------------------------------------ */
/* slot_next preserved across restart                                  */
/* ------------------------------------------------------------------ */

START_TEST(test_slot_next_preserved)
{
	struct server_state *ss1 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss1);

	/* Simulate allocating some client slots */
	ss1->ss_persist.sps_slot_next = 42;
	ss1->ss_persist_ops->server_state_save(ss1->ss_persist_ctx,
					       &ss1->ss_persist);

	server_state_fini(ss1);

	struct server_state *ss2 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss2);

	ck_assert_uint_eq(ss2->ss_persist.sps_slot_next, 42);
	server_state_fini(ss2);
}
END_TEST

/* ------------------------------------------------------------------ */
/* clean shutdown flag persists                                        */
/* ------------------------------------------------------------------ */

START_TEST(test_clean_shutdown_flag)
{
	struct server_state *ss1 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss1);

	/* fini writes clean_shutdown = 1 */
	server_state_fini(ss1);

	struct server_state *ss2 = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	ck_assert_ptr_nonnull(ss2);

	/*
	 * After clean restart, server should go straight to GRACE_ENDED
	 * (no prior clients with slot_next == 1 from fresh start).
	 */
	enum server_lifecycle lc =
		atomic_load_explicit(&ss2->ss_lifecycle, memory_order_acquire);
	ck_assert_int_eq(lc, SERVER_GRACE_ENDED);
	server_state_fini(ss2);
}
END_TEST

START_TEST(test_startup_abort_keeps_dirty_marker)
{
	struct server_state *ss = server_state_init(
		state_dir, 2049, reffs_text_case_sensitive, REFFS_STORAGE_RAM);
	struct server_persistent_state saved;

	ck_assert_ptr_nonnull(ss);
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_clean_shutdown, 0);

	server_state_abort_startup(ss);
	ck_assert_ptr_null(server_state_find());
	ck_assert_int_eq(server_persist_load(state_dir, &saved), 0);
	ck_assert_uint_eq(saved.sps_clean_shutdown, 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

static Suite *server_persist_suite(void)
{
	Suite *s = suite_create("server_persist");
	TCase *tc;

	tc = tcase_create("server_state");
	tcase_add_checked_fixture(tc, sp_setup, sp_teardown);
	tcase_add_test(tc, test_boot_seq_increases);
	tcase_add_test(tc, test_v4_marker_refuses_before_boot_state_change);
	tcase_add_test(tc, test_v4_marker_refuses_direct_server_state_save);
	tcase_add_test(tc,
		       test_boot_seq_exhaustion_preserves_persisted_identity);
	tcase_add_test(tc,
		       test_server_record_exact_read_and_unchanged_refusals);
	tcase_add_test(tc,
		       test_server_record_exact_write_and_unchanged_refusals);
	tcase_add_test(tc, test_client_slot_exhaustion_preserves_sentinel);
	tcase_add_test(tc, test_failed_slot_save_consumes_slot);
	tcase_add_test(tc, test_uncertain_postrename_sync_consumes_slot);
	tcase_add_test(tc, test_concurrent_client_slots_persist_in_order);
	tcase_add_test(tc, test_uuid_preserved);
	tcase_add_test(tc, test_slot_next_preserved);
	tcase_add_test(tc, test_clean_shutdown_flag);
	tcase_add_test(tc, test_startup_abort_keeps_dirty_marker);
	suite_add_tcase(s, tc);

	return s;
}

int main(void)
{
	int nfailed;
	Suite *s = server_persist_suite();
	SRunner *sr = srunner_create(s);

	srunner_run_all(sr, CK_NORMAL);
	nfailed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return nfailed ? 1 : 0;
}
