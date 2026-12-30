/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <check.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include <openssl/sha.h>

#include "reffs/root_identity.h"
#include "reffs/v4_native_binding.h"

struct fixture {
	char backend[64];
	char state[64];
	int state_dirfd;
	struct reffs_v4_native_binding record;
};

static unsigned int file_sync_calls, dir_sync_calls;
static unsigned int fail_file_sync_call, fail_dir_sync_call;

int reffs_v4_native_binding_sync_file(int fd)
{
	file_sync_calls++;
	if (file_sync_calls == fail_file_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_native_binding_sync_directory(int dirfd)
{
	dir_sync_calls++;
	if (dir_sync_calls == fail_dir_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static void fixture_init(struct fixture *f, bool v2)
{
	struct reffs_root_identity_v2_plan plan;
	uuid_t root, store;

	strcpy(f->backend, "/tmp/reffs-v4-bind-backend-XXXXXX");
	strcpy(f->state, "/tmp/reffs-v4-bind-state-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->backend));
	ck_assert_ptr_nonnull(mkdtemp(f->state));
	ck_assert_int_eq(reffs_root_identity_load_or_create(f->backend,
							    f->state, root),
			 0);
	if (v2) {
		ck_assert_int_eq(reffs_root_identity_plan_v2(f->backend, &plan),
				 0);
		ck_assert_int_eq(reffs_root_identity_publish_v2_offline(
					 f->backend, &plan),
				 0);
	}
	ck_assert_int_eq(reffs_root_identity_probe_transition(
				 f->backend, store, root,
				 &(enum reffs_root_identity_transition){ 0 }),
			 0);
	memset(&f->record, 0, sizeof(f->record));
	memcpy(f->record.store_id, store, 16);
	memcpy(f->record.super_id, root, 16);
	for (unsigned int i = 0; i < 16; i++)
		f->record.state_id[i] = i + 1;
	f->record.revision = 1;
	f->record.phase = REFFS_V4_NATIVE_PREPARING;
	f->state_dirfd = open(f->state, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f->state_dirfd, 0);
}

static void fixture_fini(struct fixture *f)
{
	char name[128];

	ck_assert_int_eq(close(f->state_dirfd), 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/%s", f->state,
				  REFFS_V4_NATIVE_BINDING_NAME),
			 (int)sizeof(name));
	if (unlink(name))
		ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(rmdir(f->state), 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1/root-identity",
				  f->backend),
			 (int)sizeof(name));
	ck_assert_int_eq(unlink(name), 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1/root-backend-id",
				  f->backend),
			 (int)sizeof(name));
	ck_assert_int_eq(unlink(name), 0);
	ck_assert_int_lt(snprintf(name, sizeof(name), "%s/sb_1", f->backend),
			 (int)sizeof(name));
	ck_assert_int_eq(rmdir(name), 0);
	ck_assert_int_eq(rmdir(f->backend), 0);
}

static void put_u16(uint8_t *p, uint16_t value)
{
	p[0] = value >> 8;
	p[1] = value;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = value >> (24 - 8 * i);
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = value >> (56 - 8 * i);
}

static void reseal(uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN])
{
	static const uint8_t domain[] = "REFFS-V4-NATIVE-BINDING";
	uint8_t input[sizeof(domain) + 80];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 80);
	ck_assert_ptr_nonnull(SHA256(input, sizeof(input), bytes + 80));
}

START_TEST(native_binding_literal_codec_and_refusals)
{
	struct reffs_v4_native_binding record = {
		.revision = 9, .phase = REFFS_V4_NATIVE_PREPARING
	};
	struct reffs_v4_native_binding decoded;
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN], expected[sizeof(bytes)];
	uint8_t damaged[sizeof(bytes)];

	for (unsigned int i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.super_id[i] = i + 17;
		record.state_id[i] = i + 33;
	}
	ck_assert_int_eq(reffs_v4_native_binding_encode(&record, bytes), 0);
	memset(expected, 0, sizeof(expected));
	memcpy(expected, "RFBINDV4", 8);
	put_u16(expected + 8, 4);
	put_u16(expected + 10, REFFS_V4_NATIVE_PREPARING);
	put_u32(expected + 12, sizeof(expected));
	memcpy(expected + 16, record.store_id, 16);
	memcpy(expected + 32, record.super_id, 16);
	memcpy(expected + 48, record.state_id, 16);
	put_u64(expected + 64, record.revision);
	reseal(expected);
	ck_assert_int_eq(memcmp(bytes, expected, sizeof(bytes)), 0);
	memset(&decoded, 0xa5, sizeof(decoded));
	ck_assert_int_eq(reffs_v4_native_binding_decode(bytes, sizeof(bytes),
							&decoded),
			 0);
	ck_assert_int_eq(memcmp(decoded.store_id, record.store_id, 16), 0);
	ck_assert_int_eq(memcmp(decoded.super_id, record.super_id, 16), 0);
	ck_assert_int_eq(memcmp(decoded.state_id, record.state_id, 16), 0);
	ck_assert_uint_eq(decoded.revision, record.revision);
	ck_assert_uint_eq(decoded.phase, record.phase);

	for (unsigned int kind = 0; kind < 7; kind++) {
		memcpy(damaged, bytes, sizeof(damaged));
		switch (kind) {
		case 0:
			damaged[0] ^= 1;
			break;
		case 1:
			put_u16(damaged + 8, 3);
			break;
		case 2:
			put_u16(damaged + 10, 3);
			break;
		case 3:
			put_u32(damaged + 12, sizeof(damaged) - 1);
			break;
		case 4:
			damaged[72] = 1;
			break;
		case 5:
			memset(damaged + 48, 0, 16);
			break;
		default:
			damaged[80] ^= 1;
			break;
		}
		if (kind != 6)
			reseal(damaged);
		memset(&decoded, 0xa5, sizeof(decoded));
		ck_assert_int_eq(reffs_v4_native_binding_decode(
					 damaged, sizeof(damaged), &decoded),
				 -EBADMSG);
		for (size_t i = 0; i < sizeof(decoded); i++)
			ck_assert_int_eq(((uint8_t *)&decoded)[i], 0xa5);
	}
	ck_assert_int_eq(reffs_v4_native_binding_decode(
				 bytes, sizeof(bytes) - 1, &decoded),
			 -EINVAL);
	memset(record.state_id, 0, 16);
	memset(damaged, 0xa5, sizeof(damaged));
	ck_assert_int_eq(reffs_v4_native_binding_encode(&record, damaged),
			 -EINVAL);
	for (size_t i = 0; i < sizeof(damaged); i++)
		ck_assert_int_eq(damaged[i], 0xa5);
	record.state_id[0] = 1;
	record.phase = REFFS_V4_NATIVE_ENABLED;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&record, bytes), 0);
	ck_assert_int_eq(reffs_v4_native_binding_decode(bytes, sizeof(bytes),
							&decoded),
			 0);
	ck_assert_uint_eq(decoded.phase, REFFS_V4_NATIVE_ENABLED);
}
END_TEST

START_TEST(native_binding_preparing_publication_and_retry)
{
	struct fixture f;
	struct reffs_v4_native_binding readback, conflict;
	bool linked = true;

	fixture_init(&f, true);
	memset(&readback, 0xa5, sizeof(readback));
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -ENOENT);
	for (size_t i = 0; i < sizeof(readback); i++)
		ck_assert_int_eq(((uint8_t *)&readback)[i], 0xa5);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 0);
	ck_assert_int_eq(memcmp(readback.state_id, f.record.state_id, 16), 0);
	linked = false;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 0);
	ck_assert(linked);
	conflict = f.record;
	conflict.state_id[0] ^= 1;
	linked = true;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &conflict, &linked),
			 -EEXIST);
	ck_assert(!linked);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_requires_v2_root_and_matching_pair)
{
	struct fixture f, other;
	struct reffs_v4_native_binding readback;
	bool linked = true;

	fixture_init(&f, false);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	fixture_fini(&f);

	fixture_init(&f, true);
	fixture_init(&other, true);
	linked = false;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 0);
	memset(&readback, 0xa5, sizeof(readback));
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 other.backend, f.state_dirfd, &readback),
			 -EXDEV);
	for (size_t i = 0; i < sizeof(readback); i++)
		ck_assert_int_eq(((uint8_t *)&readback)[i], 0xa5);
	linked = true;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 other.backend, other.state_dirfd,
				 ".binding.tmp", &f.record, &linked),
			 -EXDEV);
	ck_assert(!linked);
	fixture_fini(&other);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_postlink_sync_uncertainty)
{
	struct fixture f;
	struct reffs_v4_native_binding readback;
	bool linked = false;

	fixture_init(&f, true);
	fail_file_sync_call = file_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 -EIO);
	ck_assert(!linked);
	fail_file_sync_call = 0;
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -ENOENT);
	fail_dir_sync_call = dir_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 -EIO);
	ck_assert(linked);
	fail_dir_sync_call = 0;
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 0);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_refuses_temp_conflict_and_damaged_final)
{
	struct fixture f;
	struct reffs_v4_native_binding readback;
	char final_name[128];
	uint8_t byte;
	bool linked = true;
	int fd;

	fixture_init(&f, true);
	fd = openat(f.state_dirfd, ".binding.tmp", O_WRONLY | O_CREAT | O_EXCL,
		    0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 -EEXIST);
	ck_assert(!linked);
	ck_assert_int_eq(unlinkat(f.state_dirfd, ".binding.tmp", 0), 0);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_lt(snprintf(final_name, sizeof(final_name), "%s/%s",
				  f.state, REFFS_V4_NATIVE_BINDING_NAME),
			 (int)sizeof(final_name));
	fd = open(final_name, O_RDWR);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &byte, 1, 48), 1);
	byte ^= 1;
	ck_assert_int_eq(pwrite(fd, &byte, 1, 48), 1);
	ck_assert_int_eq(close(fd), 0);
	memset(&readback, 0xa5, sizeof(readback));
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(readback); i++)
		ck_assert_int_eq(((uint8_t *)&readback)[i], 0xa5);
	linked = true;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(unlink(final_name), 0);
	ck_assert_int_eq(symlink("missing-target", final_name), 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -ELOOP);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_publish_rejects_enabled_phase)
{
	struct fixture f;
	bool linked = true;

	fixture_init(&f, true);
	f.record.phase = REFFS_V4_NATIVE_ENABLED;
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 -EINVAL);
	ck_assert(linked);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_cold_read_bounds_and_file_type)
{
	struct fixture f;
	struct reffs_v4_native_binding readback;
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];
	char final_name[128];
	int fd;

	fixture_init(&f, true);
	ck_assert_int_eq(reffs_v4_native_binding_encode(&f.record, bytes), 0);
	ck_assert_int_lt(snprintf(final_name, sizeof(final_name), "%s/%s",
				  f.state, REFFS_V4_NATIVE_BINDING_NAME),
			 (int)sizeof(final_name));
	fd = open(final_name, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, bytes, sizeof(bytes) - 1),
			 sizeof(bytes) - 1);
	ck_assert_int_eq(close(fd), 0);
	memset(&readback, 0xa5, sizeof(readback));
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -EBADMSG);
	fd = open(final_name, O_WRONLY | O_APPEND);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, bytes + sizeof(bytes) - 1, 1), 1);
	ck_assert_int_eq(write(fd, bytes, 1), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -EBADMSG);
	ck_assert_int_eq(unlink(final_name), 0);
	ck_assert_int_eq(mkfifo(final_name, 0600), 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &readback),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(readback); i++)
		ck_assert_int_eq(((uint8_t *)&readback)[i], 0xa5);
	fixture_fini(&f);
}
END_TEST

static Suite *suite(void)
{
	Suite *s = suite_create("V4 native root state binding");
	TCase *core = tcase_create("offline");

	tcase_add_test(core, native_binding_literal_codec_and_refusals);
	tcase_add_test(core, native_binding_preparing_publication_and_retry);
	tcase_add_test(core, native_binding_requires_v2_root_and_matching_pair);
	tcase_add_test(core, native_binding_postlink_sync_uncertainty);
	tcase_add_test(core,
		       native_binding_refuses_temp_conflict_and_damaged_final);
	tcase_add_test(core, native_binding_publish_rejects_enabled_phase);
	tcase_add_test(core, native_binding_cold_read_bounds_and_file_type);
	suite_add_tcase(s, core);
	return s;
}

int main(void)
{
	Suite *s = suite();
	SRunner *runner = srunner_create(s);
	int failed;

	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
