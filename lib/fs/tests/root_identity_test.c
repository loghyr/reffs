/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <check.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <uuid/uuid.h>
#include <urcu.h>

#include "reffs/backend.h"
#include "reffs/dirent.h"
#include "reffs/context.h"
#include "reffs/fs.h"
#include "reffs/inode.h"
#include "reffs/ns.h"
#include "reffs/root_identity.h"
#include "reffs/super_block.h"
#include "reffs/v4_native_binding.h"

struct fixture {
	char backend[64];
	char state[64];
};

static unsigned int sync_calls;
static unsigned int fail_sync_call;
static unsigned int v2_file_sync_calls;
static unsigned int fail_v2_file_sync_call;
static unsigned int v2_replace_calls;
static unsigned int fail_v2_replace_call;
static bool force_short_record_read;
static bool force_eintr_record_read;
static bool force_eintr_eof_read;
static uint32_t test_crc(const unsigned char *data, size_t len);

ssize_t reffs_root_identity_read_record(int fd, void *buf, size_t len)
{
	if (force_eintr_record_read) {
		force_eintr_record_read = false;
		errno = EINTR;
		return -1;
	}
	if (force_short_record_read && len > 1) {
		force_short_record_read = false;
		return read(fd, buf, len / 2);
	}
	if (force_eintr_eof_read && len == 1) {
		force_eintr_eof_read = false;
		errno = EINTR;
		return -1;
	}
	return read(fd, buf, len);
}

int reffs_root_identity_sync_directory(int dirfd)
{
	sync_calls++;
	if (sync_calls == fail_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_root_identity_sync_v2_file(int fd)
{
	v2_file_sync_calls++;
	if (v2_file_sync_calls == fail_v2_file_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_root_identity_replace_v2_record(int dirfd, const char *temporary,
					  const char *name)
{
	v2_replace_calls++;
	if (v2_replace_calls == fail_v2_replace_call) {
		errno = EIO;
		return -1;
	}
	return renameat(dirfd, temporary, dirfd, name);
}

static void fixture_init(struct fixture *f)
{
	strcpy(f->backend, "/tmp/reffs-root-id-backend-XXXXXX");
	strcpy(f->state, "/tmp/reffs-root-id-state-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->backend));
	ck_assert_ptr_nonnull(mkdtemp(f->state));
}

static void fixture_fini(const struct fixture *f)
{
	char command[180];

	snprintf(command, sizeof(command), "rm -rf -- %s %s", f->backend,
		 f->state);
	ck_assert_int_eq(system(command), 0);
}

static void path(char *out, size_t capacity, const struct fixture *f,
		 const char *name)
{
	ck_assert_int_lt(snprintf(out, capacity, "%s/sb_1/%s", f->backend,
				  name),
			 (int)capacity);
}

static void replace_byte(const char *name, off_t offset, unsigned char value)
{
	int fd = open(name, O_WRONLY);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &value, 1, offset), 1);
	ck_assert_int_eq(close(fd), 0);
}

static unsigned char read_byte(const char *name, off_t offset)
{
	unsigned char value;
	int fd = open(name, O_RDONLY);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &value, 1, offset), 1);
	ck_assert_int_eq(close(fd), 0);
	return value;
}

static void assert_probe_refusal(const struct fixture *f, int expected)
{
	uuid_t backend, root;

	memset(backend, 0xa5, sizeof(backend));
	memset(root, 0x5a, sizeof(root));
	ck_assert_int_eq(reffs_root_identity_probe(f->backend, backend, root),
			 expected);
	for (size_t i = 0; i < sizeof(backend); i++) {
		ck_assert_int_eq(backend[i], 0xa5);
		ck_assert_int_eq(root[i], 0x5a);
	}
}

static void assert_transition_refusal(const struct fixture *f, int expected)
{
	uuid_t backend, root;
	enum reffs_root_identity_transition transition = 99;

	memset(backend, 0xa5, sizeof(backend));
	memset(root, 0x5a, sizeof(root));
	ck_assert_int_eq(reffs_root_identity_probe_transition(
				 f->backend, backend, root, &transition),
			 expected);
	ck_assert_int_eq(transition, 99);
	for (size_t i = 0; i < sizeof(root); i++) {
		ck_assert_int_eq(backend[i], 0xa5);
		ck_assert_int_eq(root[i], 0x5a);
	}
}

static void replace_version_with_valid_crc(const char *name, uint32_t version)
{
	unsigned char data[44];
	uint32_t encoded;
	int fd = open(name, O_RDWR);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, data, sizeof(data)), sizeof(data));
	encoded = htonl(version);
	memcpy(data + 4, &encoded, sizeof(encoded));
	encoded = htonl(test_crc(data, sizeof(data) - sizeof(encoded)));
	memcpy(data + sizeof(data) - sizeof(encoded), &encoded,
	       sizeof(encoded));
	ck_assert_int_eq(pwrite(fd, data, sizeof(data), 0), sizeof(data));
	ck_assert_int_eq(close(fd), 0);
}

static void read_identity_bytes(const char *name, unsigned char data[44])
{
	int fd = open(name, O_RDONLY);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, data, 44), 44);
	ck_assert_int_eq(close(fd), 0);
}

static void assert_v2_plan_refusal(const struct fixture *f, int expected)
{
	struct reffs_root_identity_v2_plan plan;

	memset(&plan, 0xa5, sizeof(plan));
	ck_assert_int_eq(reffs_root_identity_plan_v2(f->backend, &plan),
			 expected);
	for (size_t i = 0; i < sizeof(plan); i++)
		ck_assert_int_eq(((unsigned char *)&plan)[i], 0xa5);
}

START_TEST(root_identity_v2_plan_preserves_v1_pair)
{
	struct fixture f;
	struct reffs_root_identity_v2_plan plan;
	uuid_t published, backend, root;
	unsigned char before[2][44], after[44], expected[44];
	const char *names[] = { "root-backend-id", "root-identity" };
	char name[128];
	uint32_t value, version = 0;
	unsigned int before_sync;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	for (size_t i = 0; i < 2; i++) {
		path(name, sizeof(name), &f, names[i]);
		read_identity_bytes(name, before[i]);
	}
	before_sync = sync_calls;
	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	ck_assert_uint_eq(sync_calls, before_sync);
	for (size_t i = 0; i < 2; i++) {
		const unsigned char *planned = i ? plan.root : plan.backend;

		memcpy(expected, before[i], sizeof(expected));
		value = htonl(2);
		memcpy(expected + 4, &value, sizeof(value));
		value = htonl(test_crc(expected, sizeof(expected) - 4));
		memcpy(expected + sizeof(expected) - 4, &value, sizeof(value));
		ck_assert_int_eq(memcmp(planned, expected, sizeof(expected)),
				 0);
		path(name, sizeof(name), &f, names[i]);
		read_identity_bytes(name, after);
		ck_assert_int_eq(memcmp(after, before[i], sizeof(after)), 0);
	}
	/* The planned bytes form a matching V2 pair if later published. */
	ck_assert_int_eq(memcmp(plan.backend + 8, plan.root + 8, 32), 0);
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 0);
	ck_assert_uint_eq(version, 1);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_v2_plan_refuses_changed_or_locked_pair)
{
	struct fixture f;
	uuid_t published;
	char name[128];
	int dirfd;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	path(name, sizeof(name), &f, "root-backend-id");
	replace_version_with_valid_crc(name, 2);
	assert_v2_plan_refusal(&f, -EBADMSG);
	replace_version_with_valid_crc(name, 1);
	path(name, sizeof(name), &f, "root-identity");
	replace_byte(name, 16, read_byte(name, 16) ^ 1);
	assert_v2_plan_refusal(&f, -EBADMSG);
	fixture_fini(&f);

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1", f.backend),
			 (int)sizeof(name));
	dirfd = open(name, O_RDONLY | O_DIRECTORY);
	ck_assert_int_ge(dirfd, 0);
	ck_assert_int_eq(flock(dirfd, LOCK_EX | LOCK_NB), 0);
	assert_v2_plan_refusal(&f, -EBUSY);
	ck_assert_int_eq(close(dirfd), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_v2_offline_publish_orders_and_refuses_old_reader)
{
	struct fixture f;
	struct reffs_root_identity_v2_plan plan;
	uuid_t published, backend, root;
	enum reffs_root_identity_transition transition = 0;
	char name[128];
	unsigned char bytes[44];

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	ck_assert_int_eq(
		reffs_root_identity_publish_v2_offline(f.backend, &plan), 0);
	path(name, sizeof(name), &f, "root-backend-id");
	read_identity_bytes(name, bytes);
	ck_assert_int_eq(memcmp(bytes, plan.backend, sizeof(bytes)), 0);
	path(name, sizeof(name), &f, "root-identity");
	read_identity_bytes(name, bytes);
	ck_assert_int_eq(memcmp(bytes, plan.root, sizeof(bytes)), 0);
	ck_assert_int_eq(reffs_root_identity_probe_transition(
				 f.backend, backend, root, &transition),
			 0);
	ck_assert_int_eq(transition, REFFS_ROOT_IDENTITY_V2_PAIR);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    root),
			 -EBADMSG);
	ck_assert_int_eq(reffs_root_identity_publish_v2_offline(f.backend,
								&plan),
			 -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_v2_offline_held_pair_excludes_cooperating_holder)
{
	struct reffs_root_identity_v2_plan plan;
	struct fixture f;
	uuid_t published, expected_backend, expected_root;
	uuid_t held_backend, held_root, sentinel;
	uint32_t version = 0;
	int held = -17, status;
	pid_t child;
	char root_path[128];

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	memset(sentinel, 0xa5, sizeof(sentinel));
	memcpy(held_backend, sentinel, sizeof(sentinel));
	memcpy(held_root, sentinel, sizeof(sentinel));
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(
				 f.backend, held_backend, held_root, &held),
			 -EAGAIN);
	ck_assert_int_eq(held, -17);
	ck_assert_mem_eq(held_backend, sentinel, sizeof(sentinel));
	ck_assert_mem_eq(held_root, sentinel, sizeof(sentinel));
	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	ck_assert_int_eq(
		reffs_root_identity_publish_v2_offline(f.backend, &plan), 0);
	ck_assert_int_eq(
		reffs_root_identity_probe_version(f.backend, expected_backend,
						  expected_root, &version),
		0);
	ck_assert_uint_eq(version, REFFS_DISK_VERSION_2);
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(
				 f.backend, held_backend, held_root, &held),
			 0);
	ck_assert_int_ge(held, 0);
	ck_assert_mem_eq(held_backend, expected_backend, sizeof(uuid_t));
	ck_assert_mem_eq(held_root, expected_root, sizeof(uuid_t));
	ck_assert_int_lt(snprintf(root_path, sizeof(root_path), "%s/sb_1",
				  f.backend),
			 (int)sizeof(root_path));
	child = fork();
	ck_assert_int_ge(child, 0);
	if (child == 0) {
		int other;

		close(held);
		other = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (other < 0)
			_exit(2);
		if (flock(other, LOCK_EX | LOCK_NB) != -1 ||
		    errno != EWOULDBLOCK)
			_exit(3);
		close(other);
		_exit(0);
	}
	ck_assert_int_eq(waitpid(child, &status, 0), child);
	ck_assert(WIFEXITED(status));
	ck_assert_int_eq(WEXITSTATUS(status), 0);
	ck_assert_int_eq(close(held), 0);
	child = fork();
	ck_assert_int_ge(child, 0);
	if (child == 0) {
		int other = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

		if (other < 0 || flock(other, LOCK_EX | LOCK_NB))
			_exit(4);
		close(other);
		_exit(0);
	}
	ck_assert_int_eq(waitpid(child, &status, 0), child);
	ck_assert(WIFEXITED(status));
	ck_assert_int_eq(WEXITSTATUS(status), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_v2_offline_publish_refuses_stale_plan_and_lock)
{
	struct fixture f, other;
	struct reffs_root_identity_v2_plan plan, wrong;
	uuid_t published;
	char name[128];
	unsigned char before[44], after[44];
	int dirfd;

	fixture_init(&f);
	fixture_init(&other);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(
				 other.backend, other.state, published),
			 0);
	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	ck_assert_int_eq(reffs_root_identity_plan_v2(other.backend, &wrong), 0);
	path(name, sizeof(name), &f, "root-backend-id");
	read_identity_bytes(name, before);
	ck_assert_int_eq(reffs_root_identity_publish_v2_offline(f.backend,
								&wrong),
			 -ESTALE);
	wrong = plan;
	wrong.root[24] ^= 1;
	ck_assert_int_eq(reffs_root_identity_publish_v2_offline(f.backend,
								&wrong),
			 -ESTALE);
	read_identity_bytes(name, after);
	ck_assert_int_eq(memcmp(after, before, sizeof(after)), 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1", f.backend),
			 (int)sizeof(name));
	dirfd = open(name, O_RDONLY | O_DIRECTORY);
	ck_assert_int_ge(dirfd, 0);
	ck_assert_int_eq(flock(dirfd, LOCK_EX | LOCK_NB), 0);
	ck_assert_int_eq(reffs_root_identity_publish_v2_offline(f.backend,
								&plan),
			 -EBUSY);
	ck_assert_int_eq(close(dirfd), 0);
	fixture_fini(&other);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_v2_offline_publish_sync_stop_is_closed)
{
	for (unsigned int failed_sync = 1; failed_sync <= 2; failed_sync++) {
		struct fixture f;
		struct reffs_root_identity_v2_plan plan;
		uuid_t published, backend, root;
		enum reffs_root_identity_transition transition = 0;
		char name[128];
		unsigned char bytes[44];

		fixture_init(&f);
		ck_assert_int_eq(reffs_root_identity_load_or_create(
					 f.backend, f.state, published),
				 0);
		ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan),
				 0);
		fail_sync_call = sync_calls + failed_sync;
		ck_assert_int_eq(reffs_root_identity_publish_v2_offline(
					 f.backend, &plan),
				 -EIO);
		fail_sync_call = 0;
		ck_assert_int_eq(reffs_root_identity_probe_transition(
					 f.backend, backend, root, &transition),
				 0);
		ck_assert_int_eq(
			transition,
			failed_sync == 1 ?
				REFFS_ROOT_IDENTITY_BACKEND_V2_ROOT_V1 :
				REFFS_ROOT_IDENTITY_V2_PAIR);
		ck_assert_int_eq(reffs_root_identity_load_or_create(
					 f.backend, f.state, root),
				 -EBADMSG);
		ck_assert_int_eq(reffs_root_identity_publish_v2_offline(
					 f.backend, &plan),
				 -EBADMSG);
		path(name, sizeof(name), &f, "root-backend-id");
		read_identity_bytes(name, bytes);
		ck_assert_int_eq(memcmp(bytes, plan.backend, sizeof(bytes)), 0);
		fixture_fini(&f);
	}
}
END_TEST

START_TEST(root_identity_v2_offline_publish_previsibility_cuts)
{
	for (unsigned int phase = 0; phase < 4; phase++) {
		struct fixture f;
		struct reffs_root_identity_v2_plan plan;
		uuid_t published, backend, root;
		enum reffs_root_identity_transition transition = 0;
		char name[128], temporary[128];
		unsigned char before_backend[44], before_root[44], after[44];
		unsigned int before_file_sync, before_replace;

		fixture_init(&f);
		ck_assert_int_eq(reffs_root_identity_load_or_create(
					 f.backend, f.state, published),
				 0);
		ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan),
				 0);
		path(name, sizeof(name), &f, "root-backend-id");
		read_identity_bytes(name, before_backend);
		path(name, sizeof(name), &f, "root-identity");
		read_identity_bytes(name, before_root);
		before_file_sync = v2_file_sync_calls;
		before_replace = v2_replace_calls;
		if (phase < 2)
			fail_v2_file_sync_call = before_file_sync + phase + 1;
		else
			fail_v2_replace_call = before_replace + phase - 1;
		ck_assert_int_eq(reffs_root_identity_publish_v2_offline(
					 f.backend, &plan),
				 -EIO);
		fail_v2_file_sync_call = 0;
		fail_v2_replace_call = 0;
		ck_assert_uint_eq(v2_file_sync_calls - before_file_sync,
				  phase < 2 ? phase + 1 : phase - 1);
		ck_assert_uint_eq(v2_replace_calls - before_replace,
				  phase < 2 ? phase : phase - 1);
		ck_assert_int_eq(reffs_root_identity_probe_transition(
					 f.backend, backend, root, &transition),
				 0);
		ck_assert_int_eq(
			transition,
			(phase == 0 || phase == 2) ?
				REFFS_ROOT_IDENTITY_V1_PAIR :
				REFFS_ROOT_IDENTITY_BACKEND_V2_ROOT_V1);
		path(name, sizeof(name), &f, "root-backend-id");
		read_identity_bytes(name, after);
		ck_assert_int_eq(memcmp(after,
					(phase == 0 || phase == 2) ?
						before_backend :
						plan.backend,
					sizeof(after)),
				 0);
		path(name, sizeof(name), &f, "root-identity");
		read_identity_bytes(name, after);
		ck_assert_int_eq(memcmp(after, before_root, sizeof(after)), 0);
		ck_assert_int_eq(reffs_root_identity_load_or_create(
					 f.backend, f.state, root),
				 (phase == 0 || phase == 2) ? 0 : -EBADMSG);
		ck_assert_int_lt(snprintf(temporary, sizeof(temporary),
					  "%s/sb_1/.%s.v2.tmp.%ld", f.backend,
					  phase == 0 || phase == 2 ?
						  "root-backend-id" :
						  "root-identity",
					  (long)getpid()),
				 (int)sizeof(temporary));
		ck_assert_int_eq(access(temporary, F_OK), -1);
		ck_assert_int_eq(errno, ENOENT);
		fixture_fini(&f);
	}
}
END_TEST

START_TEST(root_identity_namespace_holds_v1_exclusion)
{
	struct fixture f;
	struct reffs_root_identity_v2_plan plan;
	struct reffs_context ctx = { .uid = getuid(), .gid = getgid() };
	uuid_t published;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	reffs_set_context(&ctx);
	reffs_fs_set_storage(REFFS_STORAGE_POSIX, f.backend);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), 0);
	ck_assert_int_eq(reffs_root_identity_publish_v2_offline(f.backend,
								&plan),
			 -EBUSY);
	ck_assert_int_eq(reffs_ns_fini(), 0);
	rcu_barrier();
	ck_assert_int_eq(
		reffs_root_identity_publish_v2_offline(f.backend, &plan), 0);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_failed_namespace_load_releases_exclusion)
{
	struct fixture f;
	struct reffs_root_identity_v2_plan plan;
	struct reffs_context ctx = { .uid = getuid(), .gid = getgid() };
	uuid_t published;
	char name[128];
	unsigned char original;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	path(name, sizeof(name), &f, "root-identity");
	original = read_byte(name, 16);
	replace_byte(name, 16, original ^ 1);
	reffs_set_context(&ctx);
	reffs_fs_set_storage(REFFS_STORAGE_POSIX, f.backend);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), -EBADMSG);
	replace_byte(name, 16, original);
	ck_assert_int_eq(
		reffs_root_identity_publish_v2_offline(f.backend, &plan), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_offline_version_probe_is_read_only)
{
	struct fixture f;
	uuid_t published, backend, root;
	unsigned char before_backend[44], before_root[44], after[44];
	char backend_name[128], root_name[128];
	uint32_t version = 99;
	unsigned int before_sync;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	path(backend_name, sizeof(backend_name), &f, "root-backend-id");
	path(root_name, sizeof(root_name), &f, "root-identity");
	before_sync = sync_calls;
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 0);
	ck_assert_uint_eq(version, 1);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	ck_assert_uint_eq(sync_calls, before_sync);

	replace_version_with_valid_crc(backend_name, 2);
	read_identity_bytes(backend_name, before_backend);
	read_identity_bytes(root_name, before_root);
	memset(backend, 0xa5, sizeof(backend));
	memset(root, 0x5a, sizeof(root));
	version = 99;
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 -EBADMSG);
	ck_assert_uint_eq(version, 99);
	for (size_t i = 0; i < sizeof(root); i++) {
		ck_assert_int_eq(backend[i], 0xa5);
		ck_assert_int_eq(root[i], 0x5a);
	}
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 -EBADMSG);
	read_identity_bytes(backend_name, after);
	ck_assert_int_eq(memcmp(after, before_backend, sizeof(after)), 0);
	read_identity_bytes(root_name, after);
	ck_assert_int_eq(memcmp(after, before_root, sizeof(after)), 0);
	ck_assert_uint_eq(sync_calls, before_sync);

	replace_version_with_valid_crc(root_name, 2);
	read_identity_bytes(backend_name, before_backend);
	read_identity_bytes(root_name, before_root);
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 0);
	ck_assert_uint_eq(version, 2);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	assert_probe_refusal(&f, -EBADMSG);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 -EBADMSG);
	read_identity_bytes(backend_name, after);
	ck_assert_int_eq(memcmp(after, before_backend, sizeof(after)), 0);
	read_identity_bytes(root_name, after);
	ck_assert_int_eq(memcmp(after, before_root, sizeof(after)), 0);
	ck_assert_uint_eq(sync_calls, before_sync);

	replace_version_with_valid_crc(backend_name, 1);
	memset(backend, 0xa5, sizeof(backend));
	memset(root, 0x5a, sizeof(root));
	version = 99;
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 -EBADMSG);
	ck_assert_uint_eq(version, 99);
	replace_version_with_valid_crc(backend_name, 2);
	replace_version_with_valid_crc(root_name, 3);
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 -EBADMSG);
	ck_assert_uint_eq(version, 99);
	for (size_t i = 0; i < sizeof(root); i++) {
		ck_assert_int_eq(backend[i], 0xa5);
		ck_assert_int_eq(root[i], 0x5a);
	}
	ck_assert_uint_eq(sync_calls, before_sync);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_transition_probe_classifies_ordered_pair)
{
	struct fixture f;
	uuid_t published, backend, root;
	enum reffs_root_identity_transition transition;
	char backend_name[128], root_name[128];
	unsigned int before_sync;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	path(backend_name, sizeof(backend_name), &f, "root-backend-id");
	path(root_name, sizeof(root_name), &f, "root-identity");
	before_sync = sync_calls;
	transition = 0;
	ck_assert_int_eq(reffs_root_identity_probe_transition(
				 f.backend, backend, root, &transition),
			 0);
	ck_assert_int_eq(transition, REFFS_ROOT_IDENTITY_V1_PAIR);
	ck_assert_int_eq(uuid_compare(root, published), 0);

	replace_version_with_valid_crc(backend_name, 2);
	transition = 0;
	ck_assert_int_eq(reffs_root_identity_probe_transition(
				 f.backend, backend, root, &transition),
			 0);
	ck_assert_int_eq(transition, REFFS_ROOT_IDENTITY_BACKEND_V2_ROOT_V1);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 -EBADMSG);

	replace_version_with_valid_crc(root_name, 2);
	transition = 0;
	ck_assert_int_eq(reffs_root_identity_probe_transition(
				 f.backend, backend, root, &transition),
			 0);
	ck_assert_int_eq(transition, REFFS_ROOT_IDENTITY_V2_PAIR);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 -EBADMSG);

	/* A root-first transition is not an approved recovery state. */
	replace_version_with_valid_crc(backend_name, 1);
	assert_transition_refusal(&f, -EBADMSG);

	/* Damaged and missing identities are not transition phases. */
	replace_version_with_valid_crc(backend_name, 2);
	replace_byte(root_name, 16, read_byte(root_name, 16) ^ 1);
	assert_transition_refusal(&f, -EBADMSG);
	replace_byte(root_name, 16, read_byte(root_name, 16) ^ 1);
	ck_assert_int_eq(unlink(root_name), 0);
	assert_transition_refusal(&f, -EBADMSG);
	ck_assert_uint_eq(sync_calls, before_sync);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_probe_reads_without_publication)
{
	struct fixture f;
	uuid_t published, backend, root;
	unsigned char before_backend[44], before_root[44], after[44];
	char name[128];
	unsigned int before_sync;
	int fd;

	fixture_init(&f);
	assert_probe_refusal(&f, -ENOENT);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1", f.backend),
			 (int)sizeof(name));
	ck_assert_int_eq(access(name, F_OK), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	path(name, sizeof(name), &f, "root-backend-id");
	fd = open(name, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, before_backend, sizeof(before_backend)),
			 sizeof(before_backend));
	ck_assert_int_eq(close(fd), 0);
	path(name, sizeof(name), &f, "root-identity");
	fd = open(name, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, before_root, sizeof(before_root)),
			 sizeof(before_root));
	ck_assert_int_eq(close(fd), 0);
	before_sync = sync_calls;
	ck_assert_int_eq(reffs_root_identity_probe(f.backend, backend, root),
			 0);
	ck_assert_int_eq(sync_calls, before_sync);
	ck_assert_int_eq(memcmp(backend, before_backend + 8, sizeof(backend)),
			 0);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	ck_assert_int_eq(memcmp(root, before_root + 24, sizeof(root)), 0);
	fd = open(name, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, after, sizeof(after)), sizeof(after));
	ck_assert_int_eq(memcmp(after, before_root, sizeof(after)), 0);
	ck_assert_int_eq(close(fd), 0);
	path(name, sizeof(name), &f, "root-backend-id");
	fd = open(name, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, after, sizeof(after)), sizeof(after));
	ck_assert_int_eq(memcmp(after, before_backend, sizeof(after)), 0);
	ck_assert_int_eq(close(fd), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_probe_refuses_partial_and_version)
{
	struct fixture f;
	uuid_t ignored;
	char name[128];

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 0);
	path(name, sizeof(name), &f, "root-identity");
	replace_version_with_valid_crc(name, 2);
	assert_probe_refusal(&f, -EBADMSG);
	fixture_fini(&f);

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 0);
	path(name, sizeof(name), &f, "root-identity");
	ck_assert_int_eq(unlink(name), 0);
	assert_probe_refusal(&f, -EBADMSG);
	fixture_fini(&f);

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 0);
	path(name, sizeof(name), &f, "root-backend-id");
	ck_assert_int_eq(unlink(name), 0);
	assert_probe_refusal(&f, -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_refuses_nonregular_record_promptly)
{
	const char *names[] = { "root-identity", "root-backend-id" };

	for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++) {
		struct fixture f;
		uuid_t ignored;
		char name[128];
		pid_t child;
		int status = 0;
		bool finished = false;

		fixture_init(&f);
		ck_assert_int_eq(reffs_root_identity_load_or_create(
					 f.backend, f.state, ignored),
				 0);
		path(name, sizeof(name), &f, names[n]);
		ck_assert_int_eq(unlink(name), 0);
		ck_assert_int_eq(mkfifo(name, 0600), 0);
		child = fork();
		ck_assert_int_ge(child, 0);
		if (!child) {
			uuid_t backend, root;
			int ret;

			memset(backend, 0xa5, sizeof(backend));
			memset(root, 0x5a, sizeof(root));
			ret = reffs_root_identity_probe(f.backend, backend,
							root);
			if (ret != -EBADMSG)
				_exit(1);
			for (size_t i = 0; i < sizeof(backend); i++)
				if (backend[i] != 0xa5 || root[i] != 0x5a)
					_exit(1);
			ret = reffs_root_identity_load_or_create(f.backend,
								 f.state, root);
			_exit(ret == -EBADMSG ? 0 : 1);
		}
		for (unsigned int i = 0; i < 200; i++) {
			if (waitpid(child, &status, WNOHANG) == child) {
				finished = true;
				break;
			}
			usleep(10000);
		}
		if (!finished) {
			kill(child, SIGKILL);
			ck_assert_int_eq(waitpid(child, &status, 0), child);
		}
		ck_assert(finished);
		ck_assert(WIFEXITED(status));
		ck_assert_int_eq(WEXITSTATUS(status), 0);
		fixture_fini(&f);
	}
}
END_TEST

START_TEST(root_identity_probe_refuses_locked_pair)
{
	struct fixture f;
	uuid_t ignored;
	char name[128];
	int dirfd;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1", f.backend),
			 (int)sizeof(name));
	dirfd = open(name, O_RDONLY | O_DIRECTORY);
	ck_assert_int_ge(dirfd, 0);
	ck_assert_int_eq(flock(dirfd, LOCK_EX | LOCK_NB), 0);
	assert_probe_refusal(&f, -EBUSY);
	ck_assert_int_eq(close(dirfd), 0);
	fixture_fini(&f);
}
END_TEST

static uint32_t test_crc(const unsigned char *data, size_t len)
{
	uint32_t crc = ~0U;

	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (unsigned int bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1U));
	}
	return ~crc;
}

static void make_valid_zero_uuid_byte(const char *name)
{
	unsigned char data[44];
	uint32_t crc;
	int fd = open(name, O_RDWR);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, data, sizeof(data)), sizeof(data));
	data[24] = 0;
	crc = htonl(test_crc(data, sizeof(data) - sizeof(crc)));
	memcpy(data + sizeof(data) - sizeof(crc), &crc, sizeof(crc));
	ck_assert_int_eq(pwrite(fd, data, sizeof(data), 0), sizeof(data));
	ck_assert_int_eq(close(fd), 0);
}

START_TEST(root_identity_two_starts)
{
	struct fixture f;
	uuid_t first, second, other;
	struct fixture f2;
	struct super_block *sb;
	struct reffs_context ctx = { .uid = getuid(), .gid = getgid() };
	struct inode *owner;

	fixture_init(&f);
	reffs_set_context(&ctx);
	reffs_fs_set_storage(REFFS_STORAGE_POSIX, f.backend);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), 0);
	sb = super_block_find(1);
	ck_assert_ptr_nonnull(sb);
	uuid_copy(first, sb->sb_uuid);
	ck_assert(!uuid_is_null(first));
	ck_assert_int_eq(reffs_fs_create("/owned", S_IFREG | 0644), 0);
	super_block_put(sb);
	ck_assert_int_eq(reffs_ns_fini(), 0);
	rcu_barrier();

	/* This creates a genuinely new superblock rather than re-reading the
	 * record while the original superblock remains live. */
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), 0);
	sb = super_block_find(1);
	ck_assert_ptr_nonnull(sb);
	uuid_copy(second, sb->sb_uuid);
	ck_assert_int_eq(uuid_compare(first, second), 0);
	reffs_fs_recover(sb);
	owner = inode_find(sb, 2);
	ck_assert_ptr_nonnull(owner);
	ck_assert(S_ISREG(owner->i_mode));
	inode_put(owner);
	super_block_put(sb);
	ck_assert_int_eq(reffs_ns_fini(), 0);
	rcu_barrier();

	fixture_init(&f2);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f2.backend,
							    f2.state, other),
			 0);
	ck_assert_int_ne(uuid_compare(first, other), 0);
	fixture_fini(&f2);
	fixture_fini(&f);
	reffs_set_context(NULL);
}
END_TEST

START_TEST(root_identity_rejects_damage)
{
	struct fixture f;
	uuid_t identity, ignored;
	char name[128];
	int fd;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    identity),
			 0);
	path(name, sizeof(name), &f, "root-identity");
	replace_byte(name, 24, read_byte(name, 24) ^ 0x80);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -EBADMSG);
	fd = open(name, O_WRONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(ftruncate(fd, 8), 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_rejects_damage_from_zero)
{
	struct fixture f;
	uuid_t identity, ignored;
	char root[128], marker[128];

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    identity),
			 0);
	path(root, sizeof(root), &f, "root-identity");
	path(marker, sizeof(marker), &f, "root-backend-id");
	make_valid_zero_uuid_byte(root);
	make_valid_zero_uuid_byte(marker);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 0);
	ck_assert_int_eq(read_byte(root, 24), 0);
	replace_byte(root, 24, read_byte(root, 24) ^ 0x80);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_retry_syncs_published_records)
{
	struct fixture f;
	uuid_t ignored, restored;
	char root[128], marker[128];
	unsigned char original_root[44], original_marker[44];
	int fd;

	fixture_init(&f);
	reffs_fs_set_storage(REFFS_STORAGE_POSIX, f.backend);
	sync_calls = 0;
	fail_sync_call = 2; /* Final sync after publishing root-identity. */
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), -EIO);
	ck_assert_ptr_null(super_block_find(1));
	ck_assert_int_eq(sync_calls, 2);
	path(root, sizeof(root), &f, "root-identity");
	path(marker, sizeof(marker), &f, "root-backend-id");
	fd = open(root, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, original_root, sizeof(original_root)),
			 sizeof(original_root));
	ck_assert_int_eq(close(fd), 0);
	fd = open(marker, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, original_marker, sizeof(original_marker)),
			 sizeof(original_marker));
	ck_assert_int_eq(close(fd), 0);

	/* A failed retry may not expose a namespace or replace either entry. */
	memset(ignored, 0x5a, sizeof(ignored));
	fail_sync_call = 3;
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -EIO);
	ck_assert_int_eq(sync_calls, 3);
	for (size_t i = 0; i < sizeof(ignored); i++)
		ck_assert_int_eq(ignored[i], 0x5a);
	ck_assert_ptr_null(super_block_find(1));

	fail_sync_call = 0;
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    restored),
			 0);
	ck_assert_int_eq(sync_calls, 4);
	ck_assert_int_eq(memcmp(restored, original_root + 24, sizeof(restored)),
			 0);
	fd = open(root, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	unsigned char current[44];
	ck_assert_int_eq(read(fd, current, sizeof(current)), sizeof(current));
	ck_assert_int_eq(memcmp(current, original_root, sizeof(current)), 0);
	ck_assert_int_eq(close(fd), 0);
	fd = open(marker, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, current, sizeof(current)), sizeof(current));
	ck_assert_int_eq(memcmp(current, original_marker, sizeof(current)), 0);
	ck_assert_int_eq(close(fd), 0);
	sync_calls = 0;
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_rejects_partial_creation)
{
	struct fixture f;
	uuid_t identity;
	char name[128];

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    identity),
			 0);
	path(name, sizeof(name), &f, "root-identity");
	ck_assert_int_eq(unlink(name), 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    identity),
			 -EBADMSG);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_rejects_unsupported_and_conflict)
{
	struct fixture a, b;
	uuid_t first, second;
	char aroot[128], broot[128];
	unsigned char record[44];
	int fd;

	fixture_init(&a);
	fixture_init(&b);
	ck_assert_int_eq(reffs_root_identity_load_or_create(a.backend, a.state,
							    first),
			 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(b.backend, b.state,
							    second),
			 0);
	path(aroot, sizeof(aroot), &a, "root-identity");
	path(broot, sizeof(broot), &b, "root-identity");
	fd = open(aroot, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, record, sizeof(record)), sizeof(record));
	close(fd);
	/* A version mutation is rejected before any new identity is minted. */
	replace_byte(aroot, 7, 2);
	ck_assert_int_eq(reffs_root_identity_load_or_create(a.backend, a.state,
							    first),
			 -EBADMSG);
	fd = open(broot, O_WRONLY | O_TRUNC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, record, sizeof(record)), sizeof(record));
	close(fd);
	assert_probe_refusal(&b, -EXDEV);
	ck_assert_int_eq(reffs_root_identity_load_or_create(b.backend, b.state,
							    second),
			 -EXDEV);
	fixture_fini(&a);
	fixture_fini(&b);
}
END_TEST

START_TEST(root_identity_rejects_legacy_and_inventory)
{
	struct fixture f;
	uuid_t ignored;
	char name[128];
	int fd;

	fixture_init(&f);
	ck_assert_int_eq(snprintf(name, sizeof(name), "%s/sb_1", f.backend) > 0,
			 1);
	ck_assert_int_eq(mkdir(name, 0700), 0);
	path(name, sizeof(name), &f, "ino_2.meta");
	fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	close(fd);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -ESTALE);
	fixture_fini(&f);

	fixture_init(&f);
	ck_assert_int_lt(snprintf(name, sizeof(name),
				  "%s/ffv2-fixed-inventory-1", f.state),
			 (int)sizeof(name));
	fd = open(name, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "legacy", 6), 6);
	close(fd);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -ESTALE);
	fd = open(name, O_RDONLY);
	ck_assert_int_ge(fd, 0);
	char bytes[6];
	ck_assert_int_eq(read(fd, bytes, sizeof(bytes)), sizeof(bytes));
	ck_assert_int_eq(memcmp(bytes, "legacy", 6), 0);
	close(fd);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_namespace_refuses_v4_binding_early)
{
	struct fixture f;
	char marker[128], root_dir[128];
	struct stat st;
	int fd;

	fixture_init(&f);
	ck_assert_int_lt(snprintf(marker, sizeof(marker), "%s/%s", f.state,
				  REFFS_V4_NATIVE_BINDING_NAME),
			 (int)sizeof(marker));
	ck_assert_int_lt(snprintf(root_dir, sizeof(root_dir), "%s/sb_1",
				  f.backend),
			 (int)sizeof(root_dir));
	fd = open(marker, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, "v", 1), 1);
	ck_assert_int_eq(close(fd), 0);
	reffs_fs_set_storage(REFFS_STORAGE_POSIX, f.backend);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), -EOPNOTSUPP);
	ck_assert_int_eq(stat(root_dir, &st), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(stat(marker, &st), 0);
	ck_assert_int_eq(st.st_size, 1);
	reffs_fs_set_storage(REFFS_STORAGE_ROCKSDB, f.backend);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), -EOPNOTSUPP);
	ck_assert_int_eq(stat(root_dir, &st), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(unlink(marker), 0);
	ck_assert_int_eq(symlink("missing-synthetic-target", marker), 0);
	reffs_fs_set_storage(REFFS_STORAGE_POSIX, f.backend);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), -EOPNOTSUPP);
	ck_assert_int_eq(stat(root_dir, &st), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(unlink(marker), 0);
	ck_assert_int_eq(reffs_ns_init_with_state(f.state), 0);
	ck_assert_int_eq(reffs_ns_fini(), 0);
	rcu_barrier();
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_creation_failure_is_closed)
{
	struct fixture f;
	uuid_t ignored;
	char name[128];

	fixture_init(&f);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1", f.backend),
			 (int)sizeof(name));
	ck_assert_int_eq(mkdir(name, 0700), 0);
	ck_assert_int_eq(chmod(name, 0500), 0);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    ignored),
			 -EACCES);
	ck_assert_int_eq(chmod(name, 0700), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_creation_race)
{
	struct fixture f;
	uuid_t parent_id, child_id;
	int pipes[2], status;
	pid_t child;

	fixture_init(&f);
	ck_assert_int_eq(pipe(pipes), 0);
	child = fork();
	ck_assert_int_ge(child, 0);
	if (child == 0) {
		close(pipes[0]);
		int ret = reffs_root_identity_load_or_create(f.backend, f.state,
							     child_id);
		if (ret || write(pipes[1], child_id, sizeof(child_id)) !=
				   sizeof(child_id))
			_exit(1);
		_exit(0);
	}
	close(pipes[1]);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    parent_id),
			 0);
	ck_assert_int_eq(read(pipes[0], child_id, sizeof(child_id)),
			 sizeof(child_id));
	close(pipes[0]);
	ck_assert_int_eq(waitpid(child, &status, 0), child);
	ck_assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	ck_assert_int_eq(uuid_compare(parent_id, child_id), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(root_identity_probe_completes_short_and_interrupted_reads)
{
	struct fixture f;
	struct reffs_root_identity_v2_plan plan;
	uuid_t published, backend, root;
	uint32_t version = 0;

	fixture_init(&f);
	ck_assert_int_eq(reffs_root_identity_load_or_create(f.backend, f.state,
							    published),
			 0);
	force_eintr_record_read = true;
	force_short_record_read = true;
	force_eintr_eof_read = true;
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 0);
	ck_assert(!force_eintr_record_read);
	ck_assert(!force_short_record_read);
	ck_assert(!force_eintr_eof_read);
	ck_assert_uint_eq(version, REFFS_DISK_VERSION_1);
	ck_assert_int_eq(uuid_compare(root, published), 0);

	ck_assert_int_eq(reffs_root_identity_plan_v2(f.backend, &plan), 0);
	ck_assert_int_eq(
		reffs_root_identity_publish_v2_offline(f.backend, &plan), 0);
	force_eintr_record_read = true;
	force_short_record_read = true;
	force_eintr_eof_read = true;
	ck_assert_int_eq(reffs_root_identity_probe_version(f.backend, backend,
							   root, &version),
			 0);
	ck_assert(!force_eintr_record_read);
	ck_assert(!force_short_record_read);
	ck_assert(!force_eintr_eof_read);
	ck_assert_uint_eq(version, REFFS_DISK_VERSION_2);
	ck_assert_int_eq(uuid_compare(root, published), 0);
	fixture_fini(&f);
}
END_TEST

static Suite *root_identity_suite(void)
{
	Suite *suite = suite_create("POSIX root identity");
	TCase *core = tcase_create("record and restart");

	tcase_add_test(core, root_identity_two_starts);
	tcase_add_test(core, root_identity_probe_reads_without_publication);
	tcase_add_test(
		core,
		root_identity_probe_completes_short_and_interrupted_reads);
	tcase_add_test(core, root_identity_offline_version_probe_is_read_only);
	tcase_add_test(core,
		       root_identity_transition_probe_classifies_ordered_pair);
	tcase_add_test(core, root_identity_v2_plan_preserves_v1_pair);
	tcase_add_test(core,
		       root_identity_v2_plan_refuses_changed_or_locked_pair);
	tcase_add_test(
		core,
		root_identity_v2_offline_publish_orders_and_refuses_old_reader);
	tcase_add_test(
		core,
		root_identity_v2_offline_held_pair_excludes_cooperating_holder);
	tcase_add_test(
		core,
		root_identity_v2_offline_publish_refuses_stale_plan_and_lock);
	tcase_add_test(core,
		       root_identity_v2_offline_publish_sync_stop_is_closed);
	tcase_add_test(core,
		       root_identity_v2_offline_publish_previsibility_cuts);
	tcase_add_test(core, root_identity_namespace_holds_v1_exclusion);
	tcase_add_test(core,
		       root_identity_failed_namespace_load_releases_exclusion);
	tcase_add_test(core, root_identity_probe_refuses_partial_and_version);
	tcase_add_test(core, root_identity_refuses_nonregular_record_promptly);
	tcase_add_test(core, root_identity_probe_refuses_locked_pair);
	tcase_add_test(core, root_identity_rejects_damage);
	tcase_add_test(core, root_identity_rejects_damage_from_zero);
	tcase_add_test(core, root_identity_retry_syncs_published_records);
	tcase_add_test(core, root_identity_rejects_partial_creation);
	tcase_add_test(core, root_identity_rejects_unsupported_and_conflict);
	tcase_add_test(core, root_identity_rejects_legacy_and_inventory);
	tcase_add_test(core, root_identity_namespace_refuses_v4_binding_early);
	tcase_add_test(core, root_identity_creation_failure_is_closed);
	tcase_add_test(core, root_identity_creation_race);
	suite_add_tcase(suite, core);
	return suite;
}

int main(void)
{
	SRunner *runner = srunner_create(root_identity_suite());
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
