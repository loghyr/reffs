/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <check.h>
#include <dirent.h>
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

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_issued_layout_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"
#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_retained_generation_file.h"
#include "nfs4/v4_return_directory.h"
#include "nfs4/v4_return_outcome.h"
#include "reffs/backend.h"
#include "reffs/filehandle_v2.h"
#include "reffs/root_identity.h"
#include "reffs/super_block.h"
#include "reffs/v4_filehandle_codec.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_native_binding.h"
#include "reffs/v4_retained_root_file.h"

struct fixture {
	char backend[64];
	char state[64];
	int state_dirfd;
	struct reffs_v4_native_binding record;
};

static unsigned int file_sync_calls, dir_sync_calls;
static unsigned int fail_file_sync_call, fail_dir_sync_call;
static unsigned int return_dir_sync_calls, fail_return_dir_sync_call;
static unsigned int scope_dir_sync_calls, fail_scope_dir_sync_call;
static unsigned int outcome_dir_sync_calls, fail_outcome_dir_sync_call;
static unsigned int grant_dir_sync_calls, fail_grant_dir_sync_call;
static unsigned int file_root_sync_calls, fail_file_root_sync_call;
static unsigned int replace_calls, fail_replace_call;
static struct fixture *mutate_binding_on_sync;
static struct fixture *mutate_root_on_sync;

int reffs_v4_return_directory_sync_dir(int dirfd)
{
	return_dir_sync_calls++;
	if (return_dir_sync_calls == fail_return_dir_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_return_scope_sync_directory(int dirfd)
{
	scope_dir_sync_calls++;
	if (scope_dir_sync_calls == fail_scope_dir_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_return_outcome_sync_directory(int dirfd)
{
	outcome_dir_sync_calls++;
	if (outcome_dir_sync_calls == fail_outcome_dir_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_issued_layout_sync_directory(int dirfd)
{
	grant_dir_sync_calls++;
	if (grant_dir_sync_calls == fail_grant_dir_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_retained_file_sync_root(int dirfd)
{
	file_root_sync_calls++;
	if (file_root_sync_calls == fail_file_root_sync_call) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static void put_file_at(int dirfd, const char *name, const uint8_t *bytes,
			size_t length);
static void
put_empty_root(struct fixture *f, uint16_t phase,
	       char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN]);

int reffs_v4_native_binding_sync_file(int fd)
{
	file_sync_calls++;
	if (mutate_binding_on_sync) {
		struct fixture *f = mutate_binding_on_sync;
		struct reffs_v4_native_binding changed = f->record;
		uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];

		mutate_binding_on_sync = NULL;
		changed.state_id[0] ^= 1;
		ck_assert_int_eq(
			reffs_v4_native_binding_encode(&changed, bytes), 0);
		put_file_at(f->state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
			    sizeof(bytes));
	}
	if (mutate_root_on_sync) {
		struct fixture *f = mutate_root_on_sync;
		char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];

		mutate_root_on_sync = NULL;
		put_empty_root(f, REFFS_V4_INODE_PREPARING, manifest_name);
	}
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

int reffs_v4_native_binding_replace(int dirfd, const char *temporary)
{
	replace_calls++;
	if (replace_calls == fail_replace_call) {
		errno = EIO;
		return -1;
	}
	return renameat(dirfd, temporary, dirfd, REFFS_V4_NATIVE_BINDING_NAME);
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

static void put_file_at(int dirfd, const char *name, const uint8_t *bytes,
			size_t length)
{
	int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
			0600);
	size_t done = 0;

	ck_assert_int_ge(fd, 0);
	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);

		ck_assert_int_gt(n, 0);
		done += (size_t)n;
	}
	ck_assert_int_eq(close(fd), 0);
}

static void
put_empty_root(struct fixture *f, uint16_t phase,
	       char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN])
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest));
	struct reffs_v4_retained_current current = { 0 };
	struct reffs_v4_inode_record inode = { 0 };
	uint8_t inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t manifest_bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
			       REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t current_bytes[REFFS_V4_RETAINED_CURRENT_LEN];
	size_t inode_length = 0, manifest_length = 0;

	ck_assert_ptr_nonnull(manifest);
	memcpy(inode.store_id, f->record.store_id, 16);
	memcpy(inode.super_id, f->record.super_id, 16);
	inode.file_id[0] = 0x51;
	inode.inode_no = 17;
	inode.revision = 1;
	inode.phase = phase;
	inode.metadata.nlink = 1;
	inode.metadata.mode = S_IFREG | 0600;
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, inode_bytes,
					       sizeof(inode_bytes),
					       &inode_length),
			 0);
	memcpy(manifest->store_id, inode.store_id, 16);
	memcpy(manifest->super_id, inode.super_id, 16);
	memcpy(manifest->file_id, inode.file_id, 16);
	manifest->manifest_id[0] = 0x61;
	manifest->inode_no = inode.inode_no;
	manifest->sequence = 1;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, manifest_bytes,
				 sizeof(manifest_bytes), &manifest_length),
			 0);
	memcpy(current.store_id, inode.store_id, 16);
	memcpy(current.file_id, inode.file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(manifest_bytes, manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_name(manifest->manifest_id,
							 manifest_name),
			 0);
	put_file_at(f->state_dirfd, "inode", inode_bytes, inode_length);
	put_file_at(f->state_dirfd, "CURRENT", current_bytes,
		    sizeof(current_bytes));
	put_file_at(f->state_dirfd, manifest_name, manifest_bytes,
		    manifest_length);
	free(manifest);
}

static void put_empty_file_child_root(
	int dirfd, const struct reffs_v4_native_binding *binding,
	uint64_t inode_no, uint8_t file_byte, uint8_t manifest_byte,
	uint32_t nominal_stride, uint32_t checksum_algorithm,
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN])
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest));
	struct reffs_v4_retained_current current = { 0 };
	struct reffs_v4_inode_record inode = { 0 };
	uint8_t inode_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t manifest_bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
			       REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t current_bytes[REFFS_V4_RETAINED_CURRENT_LEN];
	size_t inode_length = 0, manifest_length = 0;

	ck_assert_ptr_nonnull(manifest);
	memcpy(inode.store_id, binding->store_id, 16);
	memcpy(inode.super_id, binding->super_id, 16);
	inode.file_id[0] = file_byte;
	inode.inode_no = inode_no;
	inode.revision = 1;
	inode.phase = REFFS_V4_INODE_ENABLED;
	inode.metadata.nlink = 1;
	inode.metadata.mode = S_IFREG | 0600;
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, inode_bytes,
					       sizeof(inode_bytes),
					       &inode_length),
			 0);
	memcpy(manifest->store_id, inode.store_id, 16);
	memcpy(manifest->super_id, inode.super_id, 16);
	memcpy(manifest->file_id, inode.file_id, 16);
	manifest->manifest_id[0] = manifest_byte;
	manifest->inode_no = inode_no;
	manifest->sequence = 1;
	manifest->nominal_stride = nominal_stride;
	manifest->checksum_algorithm = checksum_algorithm;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, manifest_bytes,
				 sizeof(manifest_bytes), &manifest_length),
			 0);
	memcpy(current.store_id, inode.store_id, 16);
	memcpy(current.file_id, inode.file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(manifest_bytes, manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_name(manifest->manifest_id,
							 manifest_name),
			 0);
	put_file_at(dirfd, "inode", inode_bytes, inode_length);
	put_file_at(dirfd, "CURRENT", current_bytes, sizeof(current_bytes));
	put_file_at(dirfd, manifest_name, manifest_bytes, manifest_length);
	free(manifest);
}

static void remove_empty_root(struct fixture *f, const char *manifest_name)
{
	ck_assert_int_eq(unlinkat(f->state_dirfd, "inode", 0), 0);
	if (unlinkat(f->state_dirfd, "CURRENT", 0))
		ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(unlinkat(f->state_dirfd, manifest_name, 0), 0);
}

static void put_nonempty_root_roles(struct fixture *f,
				    const char *manifest_name, bool successor,
				    bool predecessor, uint32_t nominal_stride)
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));
	struct reffs_v4_retained_current current = { 0 };
	uint8_t manifest_bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
			       REFFS_V4_RETAINED_MANIFEST_ROW +
			       REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t current_bytes[REFFS_V4_RETAINED_CURRENT_LEN];
	size_t manifest_length = 0;

	ck_assert_ptr_nonnull(manifest);
	memcpy(manifest->store_id, f->record.store_id, 16);
	memcpy(manifest->super_id, f->record.super_id, 16);
	manifest->file_id[0] = 0x51;
	manifest->manifest_id[0] = 0x61;
	manifest->inode_no = 17;
	manifest->sequence = 1;
	manifest->nominal_stride = nominal_stride;
	manifest->checksum_algorithm = 1;
	manifest->high_water = 1;
	manifest->count = 1;
	manifest->rows[0].visible_id[0] = 1;
	manifest->rows[0].visible_phase = 3;
	manifest->rows[0].guard_generation = 7;
	manifest->rows[0].guard_writer = 10;
	if (successor) {
		manifest->rows[0].successor_id[0] = 2;
		manifest->rows[0].successor_phase = 1;
	}
	if (predecessor)
		manifest->rows[0].predecessor_id[0] = 3;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, manifest_bytes,
				 sizeof(manifest_bytes), &manifest_length),
			 0);
	memcpy(current.store_id, manifest->store_id, 16);
	memcpy(current.file_id, manifest->file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(manifest_bytes, manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	put_file_at(f->state_dirfd, manifest_name, manifest_bytes,
		    manifest_length);
	put_file_at(f->state_dirfd, "CURRENT", current_bytes,
		    sizeof(current_bytes));
	free(manifest);
}

static void put_nonempty_root(struct fixture *f, const char *manifest_name)
{
	put_nonempty_root_roles(f, manifest_name, false, false, 4096);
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

START_TEST(native_binding_empty_root_cold_inspection)
{
	struct fixture f, other;
	struct reffs_v4_retained_manifest *nonempty = NULL;
	struct reffs_v4_native_binding binding, unchanged_binding;
	struct reffs_v4_inode_record inode, unchanged_inode, validated_inode;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t binding_bytes[REFFS_V4_NATIVE_BINDING_LEN];
	bool linked = false;

	fixture_init(&f, true);
	fixture_init(&other, true);
	put_empty_root(&f, REFFS_V4_INODE_PREPARING, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &linked),
			 0);
	memset(&binding, 0xa5, sizeof(binding));
	memset(&inode, 0x5a, sizeof(inode));
	unchanged_binding = binding;
	unchanged_inode = inode;
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 -EAGAIN);
	ck_assert_int_eq(memcmp(&binding, &unchanged_binding, sizeof(binding)),
			 0);
	ck_assert_int_eq(memcmp(&inode, &unchanged_inode, sizeof(inode)), 0);
	f.record.phase = REFFS_V4_NATIVE_ENABLED;
	f.record.revision = 2;
	ck_assert_int_eq(
		reffs_v4_native_binding_encode(&f.record, binding_bytes), 0);
	/* Synthetic enabled bytes exercise cold inspection, not publication. */
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, binding_bytes,
		    sizeof(binding_bytes));
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 -EAGAIN);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 0);
	ck_assert_int_eq(memcmp(binding.state_id, f.record.state_id, 16), 0);
	ck_assert_uint_eq(inode.inode_no, 17);
	unchanged_binding = binding;
	unchanged_inode = inode;
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 other.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 -EXDEV);
	ck_assert_int_eq(memcmp(&binding, &unchanged_binding, sizeof(binding)),
			 0);
	ck_assert_int_eq(memcmp(&inode, &unchanged_inode, sizeof(inode)), 0);
	ck_assert_int_ne(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 18, &binding, &inode),
			 0);
	ck_assert_int_eq(memcmp(&binding, &unchanged_binding, sizeof(binding)),
			 0);
	ck_assert_int_eq(memcmp(&inode, &unchanged_inode, sizeof(inode)), 0);
	put_nonempty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.state_dirfd, "inode", f.record.store_id,
				 f.record.super_id, 17, 1, &validated_inode,
				 &nonempty),
			 0);
	ck_assert_uint_eq(nonempty->count, 1);
	reffs_v4_retained_manifest_free(nonempty);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 -EBADMSG);
	ck_assert_int_eq(memcmp(&binding, &unchanged_binding, sizeof(binding)),
			 0);
	ck_assert_int_eq(memcmp(&inode, &unchanged_inode, sizeof(inode)), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, "CURRENT", 0), 0);
	ck_assert_int_ne(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 0);
	ck_assert_int_eq(memcmp(&binding, &unchanged_binding, sizeof(binding)),
			 0);
	ck_assert_int_eq(memcmp(&inode, &unchanged_inode, sizeof(inode)), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&other);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_complete_retained_root_inspection)
{
	static const uint8_t payload[] = { 0x41, 0x42, 0x43 };
	struct reffs_v4_retained_owner retained_owner, competing_owner;
	struct reffs_v4_return_directory return_dir, other_dir, prior_dir;
	struct reffs_v4_return_scope return_scope;
	struct reffs_v4_return_scope saved_scope;
	struct reffs_v4_retained_generation generation = { 0 };
	struct reffs_v4_retained_manifest *manifest = (void *)1;
	struct reffs_v4_native_binding binding, saved_binding;
	struct reffs_v4_inode_record inode, saved_inode;
	struct reffs_filehandle_v2 handle = { .superblock_no = 7,
					      .inode_no = 17 };
	chunk_guard4 guard = { .cg_gen_id = 7, .cg_client_id = 10 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char generation_name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	char successor_name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	char predecessor_name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	char displaced_state[80];
	char displaced_return[80];
	char inventory_names[1][REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool inventory_accepted[1];
	uint8_t binding_bytes[REFFS_V4_NATIVE_BINDING_LEN];
	uint8_t scope_bytes[REFFS_V4_RETURN_SCOPE_LEN];
	uint8_t wrong_state[16];
	uint8_t object_bytes[256];
	uint8_t handle_bytes[REFFS_FILEHANDLE_V2_LEN];
	uuid_t held_store, held_root;
	size_t object_length = 0;
	size_t handle_length = 0;
	size_t return_count = 77;
	struct fixture f;
	bool linked = false;
	int fd, held;

	fixture_init(&f, true);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	f.record.phase = REFFS_V4_NATIVE_ENABLED;
	f.record.revision = 2;
	ck_assert_int_eq(
		reffs_v4_native_binding_encode(&f.record, binding_bytes), 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, binding_bytes,
		    sizeof(binding_bytes));
	memset(&binding, 0xa5, sizeof(binding));
	memset(&inode, 0x5a, sizeof(inode));
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->count, 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_ENABLED);
	reffs_v4_retained_manifest_free(manifest);

	put_nonempty_root(&f, manifest_name);
	saved_binding = binding;
	saved_inode = inode;
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 0, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);

	memcpy(generation.store_id, f.record.store_id, 16);
	memcpy(generation.super_id, f.record.super_id, 16);
	generation.file_id[0] = 0x51;
	generation.generation_id[0] = 1;
	generation.inode_no = 17;
	generation.guard_gen = guard.cg_gen_id;
	generation.guard_client = guard.cg_client_id;
	generation.owner_cohort = owner.co_cohort_id;
	generation.owner_client = owner.co_client_id;
	generation.owner_id = owner.co_id;
	generation.payload_id = 12;
	generation.algorithm = CHECKSUM_ALG_CRC32;
	generation.payload = payload;
	generation.payload_len = sizeof(payload);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(
				 generation.generation_id, generation_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.state_dirfd, ".generation.tmp", object_bytes,
				 object_length, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->count, 1);
	ck_assert_uint_eq(manifest->rows[0].visible_id[0], 1);
	reffs_v4_retained_manifest_free(manifest);
	generation.guard_gen++;
	guard.cg_gen_id++;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	put_file_at(f.state_dirfd, generation_name, object_bytes,
		    object_length);
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_ptr_eq(manifest, (void *)1);
	generation.guard_gen--;
	guard.cg_gen_id--;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	put_file_at(f.state_dirfd, generation_name, object_bytes,
		    object_length);
	ck_assert_int_eq(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 1,
						      &retained_owner),
			 0);
	ck_assert_uint_eq(retained_owner.manifest->count, 1);
	ck_assert_uint_eq(retained_owner.manifest->rows[0].visible_id[0], 1);
	ck_assert_int_eq(reffs_v4_grant_return_scan_at(
				 retained_owner.native.state_dirfd,
				 retained_owner.native.binding.store_id,
				 retained_owner.native.binding.super_id,
				 retained_owner.native.inode.file_id,
				 retained_owner.native.inode.inode_no, 100,
				 4096, NULL, 0, &return_count),
			 -EBADMSG);
	ck_assert_uint_eq(return_count, 77);
	memset(&return_dir, 0xa5, sizeof(return_dir));
	prior_dir = return_dir;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_open(
				 &retained_owner, f.backend, f.state, false,
				 &return_dir, &linked),
			 -ENOENT);
	ck_assert(!linked);
	ck_assert_mem_eq(&return_dir, &prior_dir, sizeof(return_dir));
	ck_assert_int_eq(reffs_v4_return_directory_open(
				 &retained_owner, f.backend, f.state, true,
				 &return_dir, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_ge(return_dir.dirfd, 0);
	ck_assert_str_eq(
		return_dir.name,
		"return-0000000000000011-51000000000000000000000000000000");
	ck_assert_int_eq(reffs_v4_grant_return_scan_at(
				 return_dir.dirfd,
				 retained_owner.native.binding.store_id,
				 retained_owner.native.binding.super_id,
				 retained_owner.native.inode.file_id,
				 retained_owner.native.inode.inode_no, 0, 4096,
				 NULL, 0, &return_count),
			 0);
	ck_assert_uint_eq(return_count, 0);
	memset(inventory_names, 0xa5, sizeof(inventory_names));
	inventory_accepted[0] = true;
	return_count = 77;
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &retained_owner, f.backend, f.state,
				 &return_dir, 1, 4096, inventory_names,
				 inventory_accepted, 1, &return_count),
			 -ENOENT);
	ck_assert_uint_eq(return_count, 77);
	fail_scope_dir_sync_call = scope_dir_sync_calls + 1;
	linked = false;
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope(
				 &retained_owner, f.backend, f.state,
				 &return_dir, ".scope.tmp", &linked),
			 -EIO);
	ck_assert(linked);
	fail_scope_dir_sync_call = 0;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope(
				 &retained_owner, f.backend, f.state,
				 &return_dir, ".scope.tmp", &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(reffs_v4_return_scope_read_at(
				 return_dir.dirfd,
				 retained_owner.native.binding.store_id,
				 retained_owner.native.binding.super_id,
				 retained_owner.native.binding.state_id,
				 retained_owner.native.inode.file_id,
				 retained_owner.native.inode.inode_no,
				 &return_scope),
			 0);
	ck_assert_mem_eq(return_scope.state_id,
			 retained_owner.native.binding.state_id, 16);
	saved_scope = return_scope;
	saved_scope.state_id[0] ^= 1;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_scope_publish_at(
				 return_dir.dirfd, ".scope.conflict",
				 &saved_scope, &linked),
			 -EEXIST);
	ck_assert(!linked);
	ck_assert_int_eq(
		reffs_v4_return_scope_encode(&return_scope, scope_bytes), 0);
	memset(&saved_scope, 0xa5, sizeof(saved_scope));
	scope_bytes[17] ^= 1;
	ck_assert_int_eq(reffs_v4_return_scope_decode(scope_bytes,
						      sizeof(scope_bytes),
						      &saved_scope),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(saved_scope); i++)
		ck_assert_uint_eq(((const uint8_t *)&saved_scope)[i], 0xa5);
	fd = openat(return_dir.dirfd, REFFS_V4_RETURN_SCOPE_NAME,
		    O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, scope_bytes + 17, 1, 17), 1);
	ck_assert_int_eq(close(fd), 0);
	return_count = 77;
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &retained_owner, f.backend, f.state,
				 &return_dir, 1, 4096, inventory_names,
				 inventory_accepted, 1, &return_count),
			 -EBADMSG);
	ck_assert_uint_eq(return_count, 77);
	ck_assert_uint_eq((unsigned char)inventory_names[0][0], 0xa5);
	ck_assert(inventory_accepted[0]);
	scope_bytes[17] ^= 1;
	fd = openat(return_dir.dirfd, REFFS_V4_RETURN_SCOPE_NAME,
		    O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, scope_bytes + 17, 1, 17), 1);
	ck_assert_int_eq(close(fd), 0);
	memcpy(wrong_state, retained_owner.native.binding.state_id, 16);
	wrong_state[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_return_scope_read_at(
			return_dir.dirfd,
			retained_owner.native.binding.store_id,
			retained_owner.native.binding.super_id, wrong_state,
			retained_owner.native.inode.file_id,
			retained_owner.native.inode.inode_no, &saved_scope),
		-EXDEV);
	for (size_t i = 0; i < sizeof(saved_scope); i++)
		ck_assert_uint_eq(((const uint8_t *)&saved_scope)[i], 0xa5);
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &retained_owner, f.backend, f.state,
				 &return_dir, 1, 4096, inventory_names,
				 inventory_accepted, 1, &return_count),
			 0);
	ck_assert_uint_eq(return_count, 0);
	ck_assert_uint_eq((unsigned char)inventory_names[0][0], 0xa5);
	ck_assert(inventory_accepted[0]);
	fd = openat(return_dir.dirfd, "unexpected", O_WRONLY | O_CREAT | O_EXCL,
		    0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	return_count = 77;
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &retained_owner, f.backend, f.state,
				 &return_dir, 2, 4096, inventory_names,
				 inventory_accepted, 1, &return_count),
			 -EBADMSG);
	ck_assert_uint_eq(return_count, 77);
	ck_assert_uint_eq((unsigned char)inventory_names[0][0], 0xa5);
	ck_assert(inventory_accepted[0]);
	ck_assert_int_eq(unlinkat(return_dir.dirfd, "unexpected", 0), 0);
	ck_assert_int_eq(reffs_v4_return_directory_recheck(&retained_owner,
							   f.backend, f.state,
							   &return_dir),
			 0);
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_open(
				 &retained_owner, f.backend, f.state, false,
				 &other_dir, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(reffs_v4_return_directory_close(&other_dir), 0);
	ck_assert_int_lt(snprintf(displaced_return, sizeof(displaced_return),
				  "%s.moved", return_dir.name),
			 (int)sizeof(displaced_return));
	ck_assert_int_eq(renameat(f.state_dirfd, return_dir.name, f.state_dirfd,
				  displaced_return),
			 0);
	ck_assert_int_eq(mkdirat(f.state_dirfd, return_dir.name, 0700), 0);
	ck_assert_int_eq(reffs_v4_return_directory_recheck(&retained_owner,
							   f.backend, f.state,
							   &return_dir),
			 -EXDEV);
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &retained_owner, f.backend, f.state,
				 &return_dir, 1, 4096, inventory_names,
				 inventory_accepted, 1, &return_count),
			 -EXDEV);
	ck_assert_uint_eq(return_count, 77);
	ck_assert_uint_eq((unsigned char)inventory_names[0][0], 0xa5);
	ck_assert(inventory_accepted[0]);
	ck_assert_int_eq(unlinkat(f.state_dirfd, return_dir.name, AT_REMOVEDIR),
			 0);
	ck_assert_int_eq(renameat(f.state_dirfd, displaced_return,
				  f.state_dirfd, return_dir.name),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_recheck(&retained_owner,
							   f.backend, f.state,
							   &return_dir),
			 0);
	ck_assert_int_eq(
		unlinkat(return_dir.dirfd, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(reffs_v4_return_directory_close(&return_dir), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, return_dir.name, AT_REMOVEDIR),
			 0);
	prior_dir = return_dir;
	fail_return_dir_sync_call = return_dir_sync_calls + 2;
	linked = false;
	ck_assert_int_eq(reffs_v4_return_directory_open(
				 &retained_owner, f.backend, f.state, true,
				 &return_dir, &linked),
			 -EIO);
	ck_assert(linked);
	ck_assert_mem_eq(&return_dir, &prior_dir, sizeof(return_dir));
	fail_return_dir_sync_call = 0;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_open(
				 &retained_owner, f.backend, f.state, true,
				 &return_dir, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(reffs_v4_return_directory_close(&return_dir), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, return_dir.name, AT_REMOVEDIR),
			 0);
	ck_assert_int_lt(snprintf(displaced_state, sizeof(displaced_state),
				  "%s.displaced", f.state),
			 (int)sizeof(displaced_state));
	ck_assert_int_eq(rename(f.state, displaced_state), 0);
	ck_assert_int_eq(mkdir(f.state, 0700), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(
				 &retained_owner.native, f.backend, f.state),
			 -EXDEV);
	ck_assert_int_eq(rmdir(f.state), 0);
	ck_assert_int_eq(rename(displaced_state, f.state), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(
				 &retained_owner.native, f.backend, f.state),
			 0);
	memset(&competing_owner, 0xa5, sizeof(competing_owner));
	ck_assert_int_ne(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 1,
						      &competing_owner),
			 0);
	for (size_t i = 0; i < sizeof(competing_owner); i++)
		ck_assert_uint_eq(((const uint8_t *)&competing_owner)[i], 0xa5);
	ck_assert_int_eq(reffs_v4_retained_owner_close(&retained_owner), 0);
	ck_assert_int_eq(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 1,
						      &retained_owner),
			 0);
	ck_assert_int_eq(reffs_v4_retained_owner_close(&retained_owner), 0);
	memcpy(handle.store_id, f.record.store_id, 16);
	memcpy(handle.filesystem_id, f.record.super_id, 16);
	handle.birth_id[0] = 0x51;
	ck_assert_int_eq(reffs_filehandle_v2_encode(&handle, handle_bytes,
						    sizeof(handle_bytes),
						    &handle_length),
			 0);
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_resolve_handle_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", handle_bytes, handle_length, 7, 1,
				 &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->count, 1);
	reffs_v4_retained_manifest_free(manifest);
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(
				 f.backend, held_store, held_root, &held),
			 0);
	ck_assert_mem_eq(held_store, f.record.store_id, 16);
	ck_assert_mem_eq(held_root, f.record.super_id, 16);
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->count, 1);
	reffs_v4_retained_manifest_free(manifest);
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_resolve_handle_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", handle_bytes, handle_length, 7, 1,
				 &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->count, 1);
	reffs_v4_retained_manifest_free(manifest);
	saved_binding = binding;
	saved_inode = inode;
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_resolve_handle_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", handle_bytes, handle_length, 8, 1,
				 &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);
	ck_assert_int_eq(close(held), 0);
	saved_binding = binding;
	saved_inode = inode;
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_resolve_handle_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", handle_bytes, handle_length, 8, 1,
				 &binding, &inode, &manifest),
			 -EBADMSG);
	handle.birth_id[0] ^= 1;
	ck_assert_int_eq(reffs_filehandle_v2_encode(&handle, handle_bytes,
						    sizeof(handle_bytes),
						    &handle_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_complete_resolve_handle_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", handle_bytes, handle_length, 7, 1,
				 &binding, &inode, &manifest),
			 -EBADMSG);
	handle.birth_id[0] ^= 1;
	handle.store_id[0] ^= 1;
	ck_assert_int_eq(reffs_filehandle_v2_encode(&handle, handle_bytes,
						    sizeof(handle_bytes),
						    &handle_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_complete_resolve_handle_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", handle_bytes, handle_length, 7, 1,
				 &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);

	fd = openat(f.state_dirfd, generation_name, O_RDWR | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	uint8_t damaged = object_bytes[object_length - 1] ^ 1;

	ck_assert_int_eq(pwrite(fd, &damaged, 1, object_length - 1), 1);
	ck_assert_int_eq(close(fd), 0);
	saved_binding = binding;
	saved_inode = inode;
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	memset(&competing_owner, 0xa5, sizeof(competing_owner));
	ck_assert_int_ne(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 1,
						      &competing_owner),
			 0);
	for (size_t i = 0; i < sizeof(competing_owner); i++)
		ck_assert_uint_eq(((const uint8_t *)&competing_owner)[i], 0xa5);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);

	/* An individually valid object must still agree with the selected
	 * per-file checksum algorithm at the direct join boundary. */
	generation.algorithm = CHECKSUM_ALG_SHA256;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	put_file_at(f.state_dirfd, generation_name, object_bytes,
		    object_length);
	manifest = NULL;
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.state_dirfd, "inode", f.record.store_id,
				 f.record.super_id, 17, 1, &inode, &manifest),
			 0);
	uint8_t *joined_bytes = (uint8_t *)1;
	size_t joined_length = 99;
	struct reffs_v4_retained_generation joined = { .inode_no = 99 };

	ck_assert_int_eq(reffs_v4_retained_generation_read_join_at(
				 f.state_dirfd, manifest, 0,
				 REFFS_V4_RETAINED_VISIBLE, &joined_bytes,
				 &joined_length, &joined),
			 -EBADMSG);
	ck_assert_ptr_eq(joined_bytes, (uint8_t *)1);
	ck_assert_uint_eq(joined_length, 99);
	ck_assert_uint_eq(joined.inode_no, 99);
	reffs_v4_retained_manifest_free(manifest);
	saved_inode = inode;
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);
	/* A later missing role must refuse even after the visible object has
	 * independently passed the complete-root validation. */
	generation.algorithm = CHECKSUM_ALG_CRC32;
	memset(generation.checksum, 0, sizeof(generation.checksum));
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	put_file_at(f.state_dirfd, generation_name, object_bytes,
		    object_length);
	put_nonempty_root_roles(&f, manifest_name, true, true, 4096);
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);
	memset(&competing_owner, 0xa5, sizeof(competing_owner));
	ck_assert_int_ne(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 1,
						      &competing_owner),
			 0);
	for (size_t i = 0; i < sizeof(competing_owner); i++)
		ck_assert_uint_eq(((const uint8_t *)&competing_owner)[i], 0xa5);
	generation.generation_id[0] = 2;
	generation.predecessor_id[0] = 1;
	owner.co_id = 12;
	generation.owner_id = owner.co_id;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(
				 generation.generation_id, successor_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.state_dirfd, ".successor.tmp", object_bytes,
				 object_length, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);
	generation.generation_id[0] = 3;
	generation.predecessor_id[0] = 0;
	owner.co_id = 13;
	generation.owner_id = owner.co_id;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(
				 generation.generation_id, predecessor_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.state_dirfd, ".predecessor.tmp",
				 object_bytes, object_length, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->rows[0].successor_id[0], 2);
	ck_assert_uint_eq(manifest->rows[0].predecessor_id[0], 3);
	reffs_v4_retained_manifest_free(manifest);
	ck_assert_int_eq(unlinkat(f.state_dirfd, successor_name, 0), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, predecessor_name, 0), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, generation_name, 0), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_enable_empty_and_exact_retry)
{
	struct reffs_v4_native_binding binding;
	struct reffs_v4_inode_record inode;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct fixture f;
	bool visible = true;

	fixture_init(&f, true);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 0);
	ck_assert_uint_eq(binding.revision, 2);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_int_eq(faccessat(f.state_dirfd, ".enable.tmp", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	visible = false;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 0);
	ck_assert(visible);
	uint8_t wrong_id[16];

	memcpy(wrong_id, f.record.state_id, sizeof(wrong_id));
	wrong_id[0] ^= 1;
	visible = true;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", wrong_id,
				 &visible),
			 -EXDEV);
	ck_assert(!visible);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_enable_refusals_before_visibility)
{
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct reffs_v4_native_binding binding;
	struct fixture f;
	bool visible = true;

	fixture_init(&f, true);
	put_empty_root(&f, REFFS_V4_INODE_PREPARING, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &visible),
			 0);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EAGAIN);
	ck_assert(!visible);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	put_nonempty_root(&f, manifest_name);
	visible = true;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EBADMSG);
	ck_assert(!visible);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	mutate_binding_on_sync = &f;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -ESTALE);
	ck_assert(!visible);
	ck_assert_int_eq(unlinkat(f.state_dirfd, ".enable.tmp", 0), 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &binding),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_PREPARING);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	mutate_root_on_sync = &f;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", binding.state_id,
				 &visible),
			 -EAGAIN);
	ck_assert(!visible);
	ck_assert_int_eq(unlinkat(f.state_dirfd, ".enable.tmp", 0), 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &binding),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_PREPARING);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_enable_sync_and_replace_cuts)
{
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct reffs_v4_native_binding binding;
	struct fixture f;
	bool visible = true;

	fixture_init(&f, true);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &visible),
			 0);
	fail_file_sync_call = file_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EIO);
	ck_assert(!visible);
	fail_file_sync_call = 0;
	ck_assert_int_eq(unlinkat(f.state_dirfd, ".enable.tmp", 0), 0);
	fail_replace_call = replace_calls + 1;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EIO);
	ck_assert(!visible);
	fail_replace_call = 0;
	ck_assert_int_eq(unlinkat(f.state_dirfd, ".enable.tmp", 0), 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &binding),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_PREPARING);
	fail_dir_sync_call = dir_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EIO);
	ck_assert(visible);
	fail_dir_sync_call = 0;
	ck_assert_int_eq(close(f.state_dirfd), 0);
	f.state_dirfd = open(f.state, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f.state_dirfd, 0);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &binding),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 0);
	ck_assert(visible);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_enable_exact_temp_retry_and_conflict)
{
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct reffs_v4_native_binding conflict, binding;
	struct reffs_v4_inode_record inode;
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];
	struct fixture f;
	bool visible = false;

	fixture_init(&f, true);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &visible),
			 0);
	conflict = f.record;
	conflict.phase = REFFS_V4_NATIVE_ENABLED;
	conflict.revision = 2;
	conflict.state_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&conflict, bytes), 0);
	put_file_at(f.state_dirfd, ".enable.tmp", bytes, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EEXIST);
	ck_assert(!visible);
	ck_assert_int_eq(reffs_v4_native_binding_read_at(
				 f.backend, f.state_dirfd, &binding),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_PREPARING);
	put_file_at(f.state_dirfd, ".enable.tmp", bytes, sizeof(bytes) - 1);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EBADMSG);
	ck_assert(!visible);
	ck_assert_int_eq(unlinkat(f.state_dirfd, ".enable.tmp", 0), 0);
	fail_replace_call = replace_calls + 1;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 -EIO);
	ck_assert(!visible);
	fail_replace_call = 0;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 0);
	ck_assert_uint_eq(binding.revision, 2);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_binding_complete_offline_empty_transition)
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest));
	struct reffs_v4_native_binding binding;
	struct reffs_v4_inode_record inode = { 0 }, inspected;
	uint8_t manifest_bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
			       REFFS_V4_RETAINED_MANIFEST_SEAL];
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	size_t manifest_length = 0;
	bool binding_linked = false, inode_linked = false;
	bool manifest_linked = false, current_linked = false;
	bool inode_renamed = false, enabled_visible = false;
	struct fixture f;

	ck_assert_ptr_nonnull(manifest);
	fixture_init(&f, true);
	memcpy(inode.store_id, f.record.store_id, 16);
	memcpy(inode.super_id, f.record.super_id, 16);
	inode.file_id[0] = 0x71;
	inode.inode_no = 17;
	inode.revision = 1;
	inode.phase = REFFS_V4_INODE_PREPARING;
	inode.metadata.nlink = 1;
	inode.metadata.mode = S_IFREG | 0600;
	memcpy(manifest->store_id, inode.store_id, 16);
	memcpy(manifest->super_id, inode.super_id, 16);
	memcpy(manifest->file_id, inode.file_id, 16);
	manifest->manifest_id[0] = 0x72;
	manifest->inode_no = inode.inode_no;
	manifest->sequence = 1;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, manifest_bytes,
				 sizeof(manifest_bytes), &manifest_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_name(manifest->manifest_id,
							 manifest_name),
			 0);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_at(
				 f.backend, f.state_dirfd, ".binding.tmp",
				 &f.record, &binding_linked),
			 0);
	ck_assert(binding_linked);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inspected),
			 -EAGAIN);
	ck_assert_int_eq(reffs_v4_inode_publish_preparing_at(
				 f.state_dirfd, ".inode.tmp", "inode", &inode,
				 &inode_linked),
			 0);
	ck_assert(inode_linked);
	ck_assert_int_eq(reffs_v4_retained_root_publish_initial_at(
				 f.state_dirfd, "inode", ".manifest.tmp",
				 ".current.tmp", f.record.store_id,
				 f.record.super_id, 17, manifest_bytes,
				 manifest_length, &manifest_linked,
				 &current_linked),
			 0);
	ck_assert(manifest_linked && current_linked);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.state_dirfd, ".inode-enable.tmp", "inode",
				 f.record.store_id, f.record.super_id, 17, 0,
				 &inode_renamed),
			 0);
	ck_assert(inode_renamed);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inspected),
			 -EAGAIN);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".binding-enable.tmp",
				 f.record.state_id, &enabled_visible),
			 0);
	ck_assert(enabled_visible);
	ck_assert_int_eq(close(f.state_dirfd), 0);
	f.state_dirfd = open(f.state, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f.state_dirfd, 0);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inspected),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_uint_eq(inspected.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(memcmp(inspected.file_id, inode.file_id, 16), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
	free(manifest);
}
END_TEST

START_TEST(native_binding_held_root_offline_transition)
{
	struct reffs_v4_native_binding binding, original;
	struct reffs_v4_inode_record inode;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct fixture f, v1;
	uuid_t store, root;
	bool visible = true;
	int held, wrong, v1_dir;

	fixture_init(&f, true);
	fixture_init(&v1, false);
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(f.backend, store,
							     root, &held),
			 0);
	ck_assert_mem_eq(store, f.record.store_id, 16);
	ck_assert_mem_eq(root, f.record.super_id, 16);
	wrong = openat(held, "..", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(wrong, 0);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_held_at(
				 f.backend, wrong, f.state_dirfd,
				 ".binding.tmp", &f.record, &visible),
			 -EXDEV);
	ck_assert(!visible);
	ck_assert_int_eq(close(wrong), 0);
	v1_dir = open(v1.backend, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(v1_dir, 0);
	wrong = openat(v1_dir, "sb_1", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(wrong, 0);
	memset(&binding, 0xa5, sizeof(binding));
	original = binding;
	ck_assert_int_eq(reffs_v4_native_binding_read_held_at(
				 v1.backend, wrong, v1.state_dirfd, &binding),
			 -EAGAIN);
	ck_assert_mem_eq(&binding, &original, sizeof(binding));
	ck_assert_int_eq(close(wrong), 0);
	ck_assert_int_eq(close(v1_dir), 0);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_held_at(
				 f.backend, held, f.state_dirfd, ".binding.tmp",
				 &f.record, &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(reffs_v4_native_binding_read_held_at(
				 f.backend, held, f.state_dirfd, &binding),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_PREPARING);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 -EAGAIN);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", 17, &binding, &inode),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(close(held), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
	fixture_fini(&v1);
}
END_TEST

START_TEST(native_binding_held_state_path_identity)
{
	struct reffs_v4_native_binding binding, before_binding;
	struct reffs_v4_inode_record inode, before_inode;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char linkpath[] = "/tmp/reffs-v4-state-link-XXXXXX";
	struct fixture f, other;
	uuid_t store, root;
	bool visible = false;
	int held, linkfd;

	fixture_init(&f, true);
	fixture_init(&other, true);
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(f.backend, store,
							     root, &held),
			 0);
	put_empty_root(&f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_held_at(
				 f.backend, held, f.state_dirfd, ".binding.tmp",
				 &f.record, &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_held_at(
				 f.backend, held, f.state_dirfd, f.state_dirfd,
				 "inode", 17, ".enable.tmp", f.record.state_id,
				 &visible),
			 0);
	ck_assert(visible);
	memset(&binding, 0xa5, sizeof(binding));
	memset(&inode, 0x5a, sizeof(inode));
	before_binding = binding;
	before_inode = inode;
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_held_state_at(
				 f.backend, held, other.state, f.state_dirfd,
				 f.state_dirfd, "inode", 17, &binding, &inode),
			 -EXDEV);
	ck_assert_mem_eq(&binding, &before_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &before_inode, sizeof(inode));
	linkfd = mkstemp(linkpath);
	ck_assert_int_ge(linkfd, 0);
	ck_assert_int_eq(close(linkfd), 0);
	ck_assert_int_eq(unlink(linkpath), 0);
	ck_assert_int_eq(symlink(f.state, linkpath), 0);
	ck_assert_int_ne(reffs_v4_native_binding_inspect_empty_held_state_at(
				 f.backend, held, linkpath, f.state_dirfd,
				 f.state_dirfd, "inode", 17, &binding, &inode),
			 0);
	ck_assert_mem_eq(&binding, &before_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &before_inode, sizeof(inode));
	ck_assert_int_eq(unlink(linkpath), 0);
	ck_assert_int_eq(reffs_v4_native_binding_inspect_empty_held_state_at(
				 f.backend, held, f.state, f.state_dirfd,
				 f.state_dirfd, "inode", 17, &binding, &inode),
			 0);
	ck_assert_uint_eq(binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(close(held), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
	fixture_fini(&other);
}
END_TEST

static void
make_enabled_empty_root(struct fixture *f,
			char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN])
{
	uuid_t store, root;
	bool visible = false;
	int held;

	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(f->backend, store,
							     root, &held),
			 0);
	put_empty_root(f, REFFS_V4_INODE_ENABLED, manifest_name);
	ck_assert_int_eq(reffs_v4_native_binding_publish_preparing_held_at(
				 f->backend, held, f->state_dirfd,
				 ".binding.tmp", &f->record, &visible),
			 0);
	ck_assert(visible);
	visible = false;
	ck_assert_int_eq(reffs_v4_native_binding_enable_empty_held_at(
				 f->backend, held, f->state_dirfd,
				 f->state_dirfd, "inode", 17, ".enable.tmp",
				 f->record.state_id, &visible),
			 0);
	ck_assert(visible);
	ck_assert_int_eq(close(held), 0);
}

START_TEST(native_owner_matches_selected_local_superblock)
{
	struct reffs_v4_native_root_owner owner, before, selected, untouched;
	struct reffs_v4_native_binding changed;
	struct reffs_storage_ops *ops;
	struct super_block sb = {
		.sb_id = SUPER_BLOCK_ROOT_ID,
		.sb_storage_type = REFFS_STORAGE_POSIX,
		.sb_md_type = REFFS_MD_POSIX,
		.sb_data_type = REFFS_DATA_POSIX,
	};
	struct fixture f;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char moved[sizeof(f.state) + 8];
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_native_root_owner_open_store(f.backend,
							       f.state, &owner),
			 0);
	ops = reffs_backend_compose(REFFS_MD_POSIX, REFFS_DATA_POSIX);
	ck_assert_ptr_nonnull(ops);
	sb.sb_ops = ops;
	sb.sb_backend_path = f.backend;
	memcpy(sb.sb_uuid, owner.binding.super_id, 16);
	before = owner;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(NULL, &sb,
								     f.state),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(&owner,
								     &sb, NULL),
			 -EINVAL);
	sb.sb_storage_type = REFFS_STORAGE_RAM;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EOPNOTSUPP);
	sb.sb_storage_type = REFFS_STORAGE_POSIX;
	sb.sb_data_type = REFFS_DATA_PROXY;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EOPNOTSUPP);
	sb.sb_data_type = REFFS_DATA_POSIX;
	sb.sb_proxy_binding = &sb;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EOPNOTSUPP);
	sb.sb_proxy_binding = NULL;
	sb.sb_storage_type = REFFS_STORAGE_ROCKSDB;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EOPNOTSUPP);
	sb.sb_storage_type = REFFS_STORAGE_POSIX;
	sb.sb_listener_id = 1;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EOPNOTSUPP);
	sb.sb_listener_id = 0;
	sb.sb_id = 2;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EOPNOTSUPP);
	sb.sb_id = SUPER_BLOCK_ROOT_ID;
	sb.sb_uuid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EXDEV);
	sb.sb_uuid[0] ^= 1;
	sb.sb_backend_path = f.state;
	ck_assert_int_ne(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 0);
	sb.sb_backend_path = f.backend;
	owner.binding.phase = REFFS_V4_NATIVE_PREPARING;
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EAGAIN);
	owner.binding.phase = REFFS_V4_NATIVE_ENABLED;
	changed = owner.binding;
	changed.revision++;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&changed, bytes), 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EXDEV);
	ck_assert_int_eq(reffs_v4_native_binding_encode(&owner.binding, bytes),
			 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_lt(snprintf(moved, sizeof(moved), "%s-moved", f.state),
			 (int)sizeof(moved));
	ck_assert_int_eq(rename(f.state, moved), 0);
	ck_assert_int_eq(mkdir(f.state, 0700), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 -EXDEV);
	ck_assert_int_eq(rmdir(f.state), 0);
	ck_assert_int_eq(rename(moved, f.state), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_match_superblock(
				 &owner, &sb, f.state),
			 0);
	ck_assert_mem_eq(&owner, &before, sizeof(owner));
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&owner), 0);
	memset(&selected, 0xa5, sizeof(selected));
	untouched = selected;
	sb.sb_uuid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_native_root_owner_open_selected(&sb, f.state,
								  &selected),
			 -EXDEV);
	ck_assert_mem_eq(&selected, &untouched, sizeof(selected));
	sb.sb_uuid[0] ^= 1;
	ck_assert_int_ne(reffs_v4_native_root_owner_open_selected(
				 &sb, f.backend, &selected),
			 0);
	ck_assert_mem_eq(&selected, &untouched, sizeof(selected));
	sb.sb_data_type = REFFS_DATA_PROXY;
	ck_assert_int_eq(reffs_v4_native_root_owner_open_selected(&sb, f.state,
								  &selected),
			 -EOPNOTSUPP);
	ck_assert_mem_eq(&selected, &untouched, sizeof(selected));
	sb.sb_data_type = REFFS_DATA_POSIX;
	changed = owner.binding;
	changed.phase = REFFS_V4_NATIVE_PREPARING;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&changed, bytes), 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_eq(reffs_v4_native_root_owner_open_selected(&sb, f.state,
								  &selected),
			 -EAGAIN);
	ck_assert_mem_eq(&selected, &untouched, sizeof(selected));
	changed = owner.binding;
	changed.super_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&changed, bytes), 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_ne(reffs_v4_native_root_owner_open_selected(&sb, f.state,
								  &selected),
			 0);
	ck_assert_mem_eq(&selected, &untouched, sizeof(selected));
	ck_assert_int_eq(reffs_v4_native_binding_encode(&owner.binding, bytes),
			 0);
	bytes[0] ^= 1;
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_ne(reffs_v4_native_root_owner_open_selected(&sb, f.state,
								  &selected),
			 0);
	ck_assert_mem_eq(&selected, &untouched, sizeof(selected));
	ck_assert_int_eq(reffs_v4_native_binding_encode(&owner.binding, bytes),
			 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_eq(reffs_v4_native_root_owner_open_selected(&sb, f.state,
								  &selected),
			 0);
	ck_assert_mem_eq(&selected.binding, &before.binding,
			 sizeof(selected.binding));
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&selected), 0);
	reffs_backend_free_ops(ops);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_store_inventory_keeps_per_file_profile)
{
	static const char first_name[] =
		"file-0000000000000011-51000000000000000000000000000000";
	static const char second_name[] =
		"file-0000000000000012-52000000000000000000000000000000";
	static const char duplicate_name[] =
		"file-0000000000000013-51000000000000000000000000000000";
	struct reffs_v4_retained_file_identity files[3], before[3];
	struct reffs_v4_filehandle handle = { 0 };
	struct reffs_v4_retained_file_child child, child_before;
	struct reffs_v4_native_root_owner owner;
	uint8_t handle_bytes[REFFS_V4_FILEHANDLE_LEN];
	char first_manifest[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char second_manifest[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char duplicate_manifest[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct fixture f;
	size_t count = 77;
	int first_fd, second_fd, duplicate_fd;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, first_manifest);
	ck_assert_int_eq(mkdirat(f.state_dirfd, first_name, 0700), 0);
	first_fd = openat(f.state_dirfd, first_name,
			  O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(first_fd, 0);
	ck_assert_int_eq(renameat(f.state_dirfd, "inode", first_fd, "inode"),
			 0);
	ck_assert_int_eq(
		renameat(f.state_dirfd, "CURRENT", first_fd, "CURRENT"), 0);
	ck_assert_int_eq(renameat(f.state_dirfd, first_manifest, first_fd,
				  first_manifest),
			 0);
	ck_assert_int_eq(mkdirat(f.state_dirfd, second_name, 0700), 0);
	second_fd = openat(f.state_dirfd, second_name,
			   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(second_fd, 0);
	put_empty_file_child_root(second_fd, &f.record, 18, 0x52, 0x62, 2048,
				  CHECKSUM_ALG_SHA256, second_manifest);
	ck_assert_int_eq(reffs_v4_native_root_owner_open_store(f.backend,
							       f.state, &owner),
			 0);
	memcpy(handle.filesystem_id, f.record.super_id, 16);
	handle.file_id[0] = 0x51;
	handle.sb_id = 1;
	handle.inode_no = 17;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&handle, handle_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_open_handle(
				 &owner, f.backend, f.state, handle_bytes,
				 sizeof(handle_bytes), 0, &child),
			 0);
	ck_assert_uint_eq(child.inode.inode_no, 17);
	ck_assert_mem_eq(child.inode.file_id, handle.file_id, 16);
	ck_assert_int_eq(reffs_v4_retained_file_child_close(&child), 0);
	memset(&child, 0xa5, sizeof(child));
	child_before = child;
#define HANDLE_REFUSE(error)                                                 \
	do {                                                                 \
		ck_assert_int_eq(reffs_v4_retained_file_child_open_handle(   \
					 &owner, f.backend, f.state,         \
					 handle_bytes, sizeof(handle_bytes), \
					 0, &child),                         \
				 (error));                                   \
		ck_assert_mem_eq(&child, &child_before, sizeof(child));      \
	} while (0)
	handle.file_id[0] = 0x53;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&handle, handle_bytes), 0);
	HANDLE_REFUSE(-ENOENT);
	handle.file_id[0] = 0x51;
	handle.filesystem_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&handle, handle_bytes), 0);
	HANDLE_REFUSE(-EBADMSG);
	handle.filesystem_id[0] ^= 1;
	handle.sb_id = 2;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&handle, handle_bytes), 0);
	HANDLE_REFUSE(-EBADMSG);
	handle.sb_id = 1;
	ck_assert_int_eq(reffs_v4_filehandle_encode(&handle, handle_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_open_handle(
				 &owner, f.backend, f.state, handle_bytes,
				 sizeof(handle_bytes) - 1, 0, &child),
			 -EINVAL);
	ck_assert_mem_eq(&child, &child_before, sizeof(child));
	handle_bytes[56] = 1;
	HANDLE_REFUSE(-EBADMSG);
#undef HANDLE_REFUSE
	memset(files, 0xa5, sizeof(files));
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner, f.backend, f.state, 3, 0, files, 2,
				 &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_str_eq(files[0].name, first_name);
	ck_assert_str_eq(files[1].name, second_name);
	ck_assert_uint_eq(files[0].manifest_id[0], 0x61);
	ck_assert_uint_eq(files[1].manifest_id[0], 0x62);
	ck_assert_uint_eq(files[0].manifest_sequence, 1);
	ck_assert_uint_eq(files[1].manifest_sequence, 1);
	ck_assert_uint_eq(files[0].nominal_stride, 4096);
	ck_assert_uint_eq(files[1].nominal_stride, 2048);
	ck_assert_uint_eq(files[0].checksum_algorithm, CHECKSUM_ALG_CRC32);
	ck_assert_uint_eq(files[1].checksum_algorithm, CHECKSUM_ALG_SHA256);
	ck_assert_uint_eq(files[0].high_water, 0);
	ck_assert_uint_eq(files[1].high_water, 0);
	memcpy(before, files, sizeof(before));
	count = 77;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner, f.backend, f.state, 3, 0, files, 1,
				 &count),
			 -ENOSPC);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(files, before, sizeof(files));
	ck_assert_int_eq(mkdirat(f.state_dirfd, duplicate_name, 0700), 0);
	duplicate_fd = openat(f.state_dirfd, duplicate_name,
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(duplicate_fd, 0);
	put_empty_file_child_root(duplicate_fd, &f.record, 19, 0x51, 0x63, 1024,
				  CHECKSUM_ALG_CRC32, duplicate_manifest);
	count = 77;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner, f.backend, f.state, 4, 0, files, 3,
				 &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(files, before, sizeof(files));
	ck_assert_int_eq(unlinkat(duplicate_fd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(duplicate_fd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(duplicate_fd, duplicate_manifest, 0), 0);
	ck_assert_int_eq(close(duplicate_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, duplicate_name, AT_REMOVEDIR),
			 0);
	count = 77;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner, f.backend, f.state, 3, 0, files, 2,
				 &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_mem_eq(files, before, sizeof(files));
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&owner), 0);
	ck_assert_int_eq(unlinkat(first_fd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(first_fd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(first_fd, first_manifest, 0), 0);
	ck_assert_int_eq(close(first_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, first_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(unlinkat(second_fd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(second_fd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(second_fd, second_manifest, 0), 0);
	ck_assert_int_eq(close(second_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, second_name, AT_REMOVEDIR), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_root_owner_holds_lock_until_close)
{
	struct fixture f;
	struct reffs_v4_native_root_owner owner, second, before;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &owner),
			 0);
	ck_assert_int_ge(owner.backend_dirfd, 0);
	ck_assert_int_ge(owner.root_dirfd, 0);
	ck_assert_int_ge(owner.state_dirfd, 0);
	ck_assert_mem_eq(owner.binding.store_id, f.record.store_id, 16);
	ck_assert_uint_eq(owner.binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_uint_eq(owner.inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&owner, f.backend,
							    f.state),
			 0);
	memset(&second, 0xa5, sizeof(second));
	before = second;
	ck_assert_int_eq(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &second),
			 -EBUSY);
	ck_assert_mem_eq(&second, &before, sizeof(second));
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&owner), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &second),
			 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&second), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_store_owner_survives_missing_selected_inode)
{
	static const char return_name[] =
		"return-0000000000000011-51000000000000000000000000000000";
	struct reffs_v4_native_root_owner store, second, before;
	struct reffs_v4_native_binding binding;
	struct reffs_v4_return_child discovered, saved;
	struct reffs_v4_return_scope scope = { 0 };
	struct reffs_v4_store_obligation obligation, obligation_before;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];
	char displaced[80];
	size_t found = 77;
	struct fixture f;
	bool linked;
	int return_fd;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	remove_empty_root(&f, manifest_name);
	memset(&second, 0xa5, sizeof(second));
	before = second;
	ck_assert_int_eq(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &second),
			 -ENOENT);
	ck_assert_mem_eq(&second, &before, sizeof(second));
	ck_assert_int_eq(reffs_v4_native_root_owner_open_store(f.backend,
							       f.state, &store),
			 0);
	ck_assert_uint_eq(store.binding.phase, REFFS_V4_NATIVE_ENABLED);
	ck_assert_uint_eq(store.inode.inode_no, 0);
	ck_assert_mem_eq(store.binding.store_id, f.record.store_id, 16);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&store, f.backend,
							    f.state),
			 0);
	ck_assert_int_eq(mkdirat(f.state_dirfd, return_name, 0700), 0);
	return_fd = openat(f.state_dirfd, return_name,
			   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(return_fd, 0);
	memcpy(scope.store_id, store.binding.store_id, 16);
	memcpy(scope.super_id, store.binding.super_id, 16);
	memcpy(scope.state_id, store.binding.state_id, 16);
	scope.file_id[0] = 0x51;
	scope.inode_no = 17;
	ck_assert_int_eq(reffs_v4_return_scope_publish_at(
				 return_fd, ".scope-test", &scope, &linked),
			 0);
	ck_assert(linked);
	memset(&discovered, 0xa5, sizeof(discovered));
	saved = discovered;
	ck_assert_int_eq(reffs_v4_return_directory_discover_store(
				 &store, f.backend, f.state, 64, &discovered, 0,
				 &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 77);
	ck_assert_mem_eq(&discovered, &saved, sizeof(saved));
	ck_assert_int_eq(reffs_v4_return_directory_discover_store(
				 &store, f.backend, f.state, 64, &discovered, 1,
				 &found),
			 0);
	ck_assert_uint_eq(found, 1);
	ck_assert_str_eq(discovered.name, return_name);
	ck_assert_uint_eq(discovered.scope.inode_no, 17);
	memset(&obligation, 0xa5, sizeof(obligation));
	obligation_before = obligation;
	found = 77;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &store, f.backend, f.state, 64, 1, 0, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 &obligation, 1, &found),
			 -ENOENT);
	ck_assert_uint_eq(found, 77);
	ck_assert_mem_eq(&obligation, &obligation_before, sizeof(obligation));
	saved = discovered;
	found = 77;
	ck_assert_int_eq(mkdirat(f.state_dirfd, "return-bad", 0700), 0);
	ck_assert_int_eq(reffs_v4_return_directory_discover_store(
				 &store, f.backend, f.state, 64, &discovered, 1,
				 &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 77);
	ck_assert_mem_eq(&discovered, &saved, sizeof(saved));
	ck_assert_int_eq(unlinkat(f.state_dirfd, "return-bad", AT_REMOVEDIR),
			 0);
	ck_assert_int_eq(renameat(return_fd, REFFS_V4_RETURN_SCOPE_NAME,
				  return_fd, ".hidden-scope"),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_discover_store(
				 &store, f.backend, f.state, 64, &discovered, 1,
				 &found),
			 -ENOENT);
	ck_assert_uint_eq(found, 77);
	ck_assert_mem_eq(&discovered, &saved, sizeof(saved));
	ck_assert_int_eq(renameat(return_fd, ".hidden-scope", return_fd,
				  REFFS_V4_RETURN_SCOPE_NAME),
			 0);
	ck_assert_int_eq(unlinkat(return_fd, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(close(return_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, return_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_open_store(
				 f.backend, f.state, &second),
			 -EBUSY);
	ck_assert_mem_eq(&second, &before, sizeof(second));
	ck_assert_int_lt(snprintf(displaced, sizeof(displaced), "%s.moved",
				  f.state),
			 (int)sizeof(displaced));
	ck_assert_int_eq(rename(f.state, displaced), 0);
	ck_assert_int_eq(mkdir(f.state, 0700), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&store, f.backend,
							    f.state),
			 -EXDEV);
	ck_assert_int_eq(rmdir(f.state), 0);
	ck_assert_int_eq(rename(displaced, f.state), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&store, f.backend,
							    f.state),
			 0);
	binding = store.binding;
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&store), 0);
	binding.store_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&binding, bytes), 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_eq(reffs_v4_native_root_owner_open_store(
				 f.backend, f.state, &second),
			 -EXDEV);
	ck_assert_mem_eq(&second, &before, sizeof(second));
	binding.store_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_native_binding_encode(&binding, bytes), 0);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes,
		    sizeof(bytes));
	ck_assert_int_eq(reffs_v4_native_root_owner_open_store(
				 f.backend, f.state, &second),
			 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&second), 0);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_root_owner_detects_state_path_replacement)
{
	struct fixture f;
	struct reffs_v4_native_root_owner owner;
	struct reffs_v4_native_binding binding;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char moved[sizeof(f.state) + 8];
	char moved_backend[sizeof(f.backend) + 8];

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &owner),
			 0);
	ck_assert_int_lt(snprintf(moved, sizeof(moved), "%s-moved", f.state),
			 (int)sizeof(moved));
	ck_assert_int_eq(rename(f.state, moved), 0);
	ck_assert_int_eq(mkdir(f.state, 0700), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&owner, f.backend,
							    f.state),
			 -EXDEV);
	ck_assert_int_eq(reffs_v4_native_binding_read_held_at(
				 f.backend, owner.root_dirfd, owner.state_dirfd,
				 &binding),
			 0);
	ck_assert_mem_eq(binding.state_id, f.record.state_id, 16);
	ck_assert_int_eq(rmdir(f.state), 0);
	ck_assert_int_eq(rename(moved, f.state), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&owner, f.backend,
							    f.state),
			 0);
	ck_assert_int_lt(snprintf(moved_backend, sizeof(moved_backend),
				  "%s-moved", f.backend),
			 (int)sizeof(moved_backend));
	ck_assert_int_eq(rename(f.backend, moved_backend), 0);
	ck_assert_int_eq(mkdir(f.backend, 0700), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&owner, f.backend,
							    f.state),
			 -EXDEV);
	ck_assert_int_eq(rmdir(f.backend), 0);
	ck_assert_int_eq(rename(moved_backend, f.backend), 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_recheck(&owner, f.backend,
							    f.state),
			 0);
	ck_assert_int_eq(reffs_v4_native_root_owner_close(&owner), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_root_owner_refuses_v1_without_publishing)
{
	struct fixture f;
	struct reffs_v4_native_root_owner owner, before;

	fixture_init(&f, false);
	memset(&owner, 0x5a, sizeof(owner));
	before = owner;
	ck_assert_int_eq(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &owner),
			 -EAGAIN);
	ck_assert_mem_eq(&owner, &before, sizeof(owner));
	fixture_fini(&f);
}
END_TEST

START_TEST(native_root_owner_refuses_damaged_binding_and_releases_lock)
{
	struct fixture f;
	struct reffs_v4_native_root_owner owner, before;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t damaged[REFFS_V4_NATIVE_BINDING_LEN] = { 0 };
	uuid_t store, root;
	int held;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	put_file_at(f.state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, damaged,
		    sizeof(damaged));
	memset(&owner, 0x5a, sizeof(owner));
	before = owner;
	ck_assert_int_ne(reffs_v4_native_root_owner_open_empty(
				 f.backend, f.state, "inode", 17, &owner),
			 0);
	ck_assert_mem_eq(&owner, &before, sizeof(owner));
	ck_assert_int_eq(reffs_root_identity_hold_v2_offline(f.backend, store,
							     root, &held),
			 0);
	ck_assert_int_eq(close(held), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_complete_root_refuses_object_longer_than_stride)
{
	static const uint8_t payload[] = { 0x41, 0x42, 0x43 };
	struct reffs_v4_retained_generation generation = { 0 };
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_native_binding binding, saved_binding;
	struct reffs_v4_inode_record inode, saved_inode;
	chunk_guard4 guard = { .cg_gen_id = 7, .cg_client_id = 10 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };
	uint8_t object_bytes[256];
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char generation_name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	size_t object_length = 0;
	struct fixture f;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	memcpy(generation.store_id, f.record.store_id, 16);
	memcpy(generation.super_id, f.record.super_id, 16);
	generation.file_id[0] = 0x51;
	generation.generation_id[0] = 1;
	generation.inode_no = 17;
	generation.guard_gen = guard.cg_gen_id;
	generation.guard_client = guard.cg_client_id;
	generation.owner_cohort = owner.co_cohort_id;
	generation.owner_client = owner.co_client_id;
	generation.owner_id = owner.co_id;
	generation.payload_id = 12;
	generation.algorithm = CHECKSUM_ALG_CRC32;
	generation.payload = payload;
	generation.payload_len = sizeof(payload);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, payload,
				 sizeof(payload), generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, object_bytes,
				 sizeof(object_bytes), &object_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(
				 generation.generation_id, generation_name),
			 0);
	put_file_at(f.state_dirfd, generation_name, object_bytes,
		    object_length);
	put_nonempty_root_roles(&f, manifest_name, false, false, 3);
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 0);
	ck_assert_uint_eq(manifest->nominal_stride, 3);
	reffs_v4_retained_manifest_free(manifest);
	saved_binding = binding;
	saved_inode = inode;
	put_nonempty_root_roles(&f, manifest_name, false, false, 2);
	manifest = (void *)1;
	ck_assert_int_eq(reffs_v4_retained_complete_inspect_at(
				 f.backend, f.state_dirfd, f.state_dirfd,
				 "inode", 17, 1, &binding, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&binding, &saved_binding, sizeof(binding));
	ck_assert_mem_eq(&inode, &saved_inode, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)1);
	ck_assert_int_eq(unlinkat(f.state_dirfd, generation_name, 0), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_retained_read_batch_visible_hole_and_budget)
{
	static const uint8_t visible_payload[] = { 0x41, 0x42, 0x43 };
	static const uint8_t private_payload[] = { 0x91, 0x92, 0x93 };
	struct reffs_v4_retained_manifest *manifest;
	struct reffs_v4_retained_current current = { 0 };
	struct reffs_v4_retained_generation generation = { 0 };
	struct reffs_v4_retained_owner owner;
	struct reffs_v4_retained_read_batch batch, before;
	CHUNK_READ4res wire;
	chunk_guard4 accepted = { .cg_gen_id = 7, .cg_client_id = 10 };
	chunk_owner4 writer = { .co_cohort_id = 9,
				.co_client_id = 10,
				.co_id = 11 };
	uint8_t manifest_bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
			       REFFS_V4_RETAINED_MANIFEST_ROW +
			       REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t current_bytes[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t object_bytes[256];
	uint8_t visible_stored_checksum[4];
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char object_names[2][REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	size_t manifest_length = 0, object_length = 0;
	uint32_t pending_guard;
	struct fixture f;
	int fd;
	uint8_t damaged;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	manifest = calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));
	ck_assert_ptr_nonnull(manifest);
	memcpy(manifest->store_id, f.record.store_id, 16);
	memcpy(manifest->super_id, f.record.super_id, 16);
	manifest->file_id[0] = 0x51;
	manifest->manifest_id[0] = 0x61;
	manifest->inode_no = 17;
	manifest->sequence = 1;
	manifest->nominal_stride = 3;
	manifest->checksum_algorithm = CHECKSUM_ALG_CRC32;
	manifest->high_water = 2;
	manifest->count = 1;
	manifest->rows[0].visible_id[0] = 1;
	manifest->rows[0].visible_phase = 3;
	manifest->rows[0].successor_id[0] = 2;
	manifest->rows[0].successor_phase = 1;
	manifest->rows[0].guard_generation = 9;
	manifest->rows[0].guard_writer = 10;
	pending_guard = manifest->rows[0].guard_generation;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, manifest_bytes,
				 sizeof(manifest_bytes), &manifest_length),
			 0);
	memcpy(current.store_id, manifest->store_id, 16);
	memcpy(current.file_id, manifest->file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(manifest_bytes, manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	put_file_at(f.state_dirfd, manifest_name, manifest_bytes,
		    manifest_length);
	put_file_at(f.state_dirfd, "CURRENT", current_bytes,
		    sizeof(current_bytes));
	memcpy(generation.store_id, manifest->store_id, 16);
	memcpy(generation.super_id, manifest->super_id, 16);
	memcpy(generation.file_id, manifest->file_id, 16);
	generation.inode_no = 17;
	generation.index = 0;
	generation.guard_gen = accepted.cg_gen_id;
	generation.guard_client = accepted.cg_client_id;
	generation.owner_cohort = writer.co_cohort_id;
	generation.owner_client = writer.co_client_id;
	generation.owner_id = writer.co_id;
	generation.payload_id = 12;
	generation.algorithm = CHECKSUM_ALG_CRC32;
	for (unsigned int i = 0; i < 2; i++) {
		generation.generation_id[0] = i + 1;
		generation.guard_gen = i ? pending_guard : accepted.cg_gen_id;
		writer.co_id = 11 + i;
		generation.owner_id = writer.co_id;
		chunk_guard4 stored_guard = {
			.cg_gen_id = generation.guard_gen,
			.cg_client_id = accepted.cg_client_id,
		};
		generation.payload = i ? private_payload : visible_payload;
		generation.payload_len = sizeof(visible_payload);
		ck_assert_int_eq(
			chunk_checksum_generation_digest(
				generation.algorithm, &stored_guard, &writer,
				generation.payload_id, generation.payload,
				generation.payload_len, generation.checksum,
				&generation.checksum_len),
			0);
		if (!i)
			memcpy(visible_stored_checksum, generation.checksum,
			       sizeof(visible_stored_checksum));
		ck_assert_int_eq(reffs_v4_retained_generation_encode(
					 &generation, object_bytes,
					 sizeof(object_bytes), &object_length),
				 0);
		ck_assert_int_eq(reffs_v4_retained_generation_name(
					 generation.generation_id,
					 object_names[i]),
				 0);
		put_file_at(f.state_dirfd, object_names[i], object_bytes,
			    object_length);
	}
	free(manifest);
	ck_assert_int_eq(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 1, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100,
							 220, &batch),
			 0);
	ck_assert_int_eq(batch.prefix.status, NFS4_OK);
	ck_assert_uint_eq(batch.prefix.count, 2);
	ck_assert(batch.prefix.eof);
	ck_assert_int_eq(batch.entries[0].status, NFS4_OK);
	ck_assert_mem_eq(batch.entries[0].payload, visible_payload, 3);
	ck_assert_uint_eq(batch.entries[0].current_guard.cg_gen_id, 9);
	checksum4 response = {
		.cs_algorithm = CHECKSUM_ALG_CRC32,
		.cs_value = {
			.cs_value_len = batch.entries[0].response_checksum_len,
			.cs_value_val = (char *)batch.entries[0].response_checksum,
		},
	};
	ck_assert_int_eq(chunk_checksum_generation_verify(
				 &response, &batch.entries[0].current_guard,
				 &batch.entries[0].owner,
				 batch.entries[0].payload_id,
				 batch.entries[0].payload, 3),
			 0);
	ck_assert_int_ne(memcmp(batch.entries[0].response_checksum,
				visible_stored_checksum,
				sizeof(visible_stored_checksum)),
			 0);
	ck_assert_int_eq(batch.entries[1].status, NFS4ERR_NOENT);
	ck_assert_mem_eq(batch.entries[1].payload, "\0\0\0", 3);
	ck_assert_int_ne(memcmp(batch.entries[0].payload, private_payload, 3),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(
				 &batch.prefix, batch.entries,
				 CHECKSUM_ALG_CRC32, 100, &wire),
			 0);
	ck_assert_int_eq(wire.crr_status, NFS4_OK);
	ck_assert_uint_eq(
		wire.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 2);
	reffs_v4_retained_read_batch_free(&batch);
	ck_assert_ptr_null(batch.entries);
	ck_assert_mem_eq(wire.CHUNK_READ4res_u.crr_resok4.crr_chunks
				 .crr_chunks_val[0]
				 .cr_chunk.cr_chunk_val,
			 visible_payload, 3);
	ck_assert_int_eq(wire.CHUNK_READ4res_u.crr_resok4.crr_chunks
				 .crr_chunks_val[1]
				 .cr_status,
			 NFS4ERR_NOENT);
	reffs_v4_checksum_plan_read_wire_free(&wire);
	owner.manifest->file_id[0] ^= 1;
	memset(&batch, 0xa5, sizeof(batch));
	before = batch;
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100,
							 220, &batch),
			 -EBADMSG);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	owner.manifest->file_id[0] ^= 1;
	owner.manifest->rows[0].visible_id[0] = 0;
	owner.manifest->rows[0].visible_phase = 0;
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 1, 100,
							 160, &batch),
			 0);
	ck_assert_int_eq(batch.prefix.status, NFS4_OK);
	ck_assert_uint_eq(batch.prefix.count, 1);
	ck_assert_int_eq(batch.entries[0].status, NFS4ERR_NOENT);
	ck_assert_mem_eq(batch.entries[0].payload, "\0\0\0", 3);
	reffs_v4_retained_read_batch_free(&batch);
	owner.manifest->rows[0].predecessor_id[0] = 1;
	memset(&batch, 0xa5, sizeof(batch));
	before = batch;
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100,
							 220, &batch),
			 -EOPNOTSUPP);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	owner.manifest->rows[0].visible_id[0] = 1;
	owner.manifest->rows[0].visible_phase = 3;
	owner.manifest->rows[0].predecessor_id[0] = 0;
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100,
							 160, &batch),
			 0);
	ck_assert_int_eq(batch.prefix.status, NFS4_OK);
	ck_assert_uint_eq(batch.prefix.count, 1);
	ck_assert(!batch.prefix.eof);
	reffs_v4_retained_read_batch_free(&batch);
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100,
							 159, &batch),
			 0);
	ck_assert_int_eq(batch.prefix.status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(batch.prefix.count, 0);
	ck_assert_ptr_null(batch.entries);
	ck_assert_ptr_null(batch.owned_bytes);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(
				 &batch.prefix, batch.entries,
				 CHECKSUM_ALG_CRC32, 100, &wire),
			 0);
	ck_assert_int_eq(wire.crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_READ4res, &wire), 4);
	reffs_v4_checksum_plan_read_wire_free(&wire);
	reffs_v4_retained_read_batch_free(&batch);
	fd = openat(f.state_dirfd, object_names[0], O_RDWR | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &damaged, 1, object_length - 1), 1);
	damaged ^= 1;
	ck_assert_int_eq(pwrite(fd, &damaged, 1, object_length - 1), 1);
	ck_assert_int_eq(close(fd), 0);
	/* An unfittable empty reply is refused before touching a selected
	 * object, even when that object is now damaged. */
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100, 99,
							 &batch),
			 0);
	ck_assert_int_eq(batch.prefix.status, NFS4ERR_REP_TOO_BIG);
	reffs_v4_retained_read_batch_free(&batch);
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 2, 1, 100,
							 100, &batch),
			 0);
	ck_assert_int_eq(batch.prefix.status, NFS4_OK);
	ck_assert_uint_eq(batch.prefix.count, 0);
	ck_assert(batch.prefix.eof);
	reffs_v4_retained_read_batch_free(&batch);
	memset(&batch, 0xa5, sizeof(batch));
	before = batch;
	ck_assert_int_eq(reffs_v4_retained_read_batch_at(&owner, f.backend,
							 f.state, 0, 2, 100,
							 220, &batch),
			 -EBADMSG);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	ck_assert_int_eq(reffs_v4_retained_owner_close(&owner), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, object_names[0], 0), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, object_names[1], 0), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_return_acceptance_held_owner_and_cold_outcome)
{
	static const uint8_t raw_body[] = {
		0,    0,    0,	  1,	1,    2,    3,	  4,	5,    6,
		7,    8,    0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
		0,    0,    0,	  0,	0x24, 0x25, 0x26, 0x27, 0x28, 0x29,
		0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0,	  0,	0,    1,
		0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
		0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0,	  0,	0,    5,
		0,    0,    0,	  83,	0,    0,    0,	  0,
	};
	uint8_t duplicate_body[4 + 2 * (sizeof(raw_body) - 8) + 4];
	struct reffs_v4_retained_owner owner;
	struct reffs_v4_retained_owner second_scope_owner;
	struct reffs_v4_return_directory directory;
	struct reffs_v4_return_directory joined;
	struct reffs_v4_return_directory second_scope_directory;
	struct reffs_v4_retained_file_child file_child;
	struct reffs_v4_retained_file_child second_file_child;
	struct reffs_v4_return_directory second_joined;
	struct reffs_v4_return_acceptance second_acceptance, second_before;
	struct reffs_v4_return_child discovered;
	struct reffs_v4_return_acceptance result, before, duplicated;
	struct reffs_v4_issued_layout grant = { 0 };
	struct reffs_v4_issued_layout bad_grant;
	struct reffs_v4_issued_layout second_file_grant;
	struct reffs_v4_issued_layout max_serial_grant;
	struct reffs_v4_ioerr_batch proposed = { 0 };
	struct reffs_v4_ioerr_batch second_file_batch;
	struct reffs_v4_ioerr_batch second_file_proposed;
	struct reffs_v4_ioerr_receipt second_file_receipt;
	uint8_t second_file_seals[32];
	ffv2_layout4 layout = { 0 };
	ffv2_mirror4 mirror = { 0 };
	ffv2_stripes4 stripe = { 0 };
	ffv2_data_server4 server = { 0 };
	ffv2_file_info4 info = { 0 };
	uint8_t body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	char bad_grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	char second_grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	char second_file_grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	char max_serial_grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	char second_file_batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char second_file_receipt_name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	char second_file_outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	char names[16][REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool accepted[16];
	struct reffs_v4_repair_obligation obligations[4], obligation_before[4];
	struct reffs_v4_repair_obligation joined_obligations[4],
		joined_before[4];
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	static const char file_child_name[] =
		"file-0000000000000011-51000000000000000000000000000000";
	static const char orphan_name[] =
		"return-0000000000000012-52000000000000000000000000000000";
	static const char second_file_name[] =
		"file-0000000000000012-52000000000000000000000000000000";
	static const char third_file_name[] =
		"file-0000000000000013-53000000000000000000000000000000";
	static const char reused_inode_file_name[] =
		"file-0000000000000011-53000000000000000000000000000000";
	static const char fourth_file_name[] =
		"file-0000000000000014-54000000000000000000000000000000";
	struct reffs_v4_store_obligation store_obligations[5], store_before[5];
	struct reffs_v4_return_child store_children[2];
	struct reffs_v4_retained_file_identity file_children[2], file_before[2];
	struct reffs_v4_retained_file_identity combined_files[3],
		combined_files_before[3];
	struct reffs_v4_store_obligation combined_obligations[5],
		combined_obligations_before[5];
	struct reffs_v4_store_grant cold_grants[4], cold_grants_before[4];
	uint8_t cold_grant_bodies[4 * REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint8_t cold_grant_bodies_before[sizeof(cold_grant_bodies)];
	struct reffs_v4_store_cold_limits cold_limits = {
		.max_state_entries = 64,
		.max_file_children = 3,
		.max_return_children = 2,
		.max_rows = 0,
		.max_return_entries = 16,
		.max_batch_bytes = REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
	};
	struct reffs_v4_inode_record second_inode;
	struct reffs_v4_inode_record third_preparing;
	struct reffs_v4_retained_manifest third_manifest = { 0 };
	struct reffs_v4_retained_file_child created_child, created_before;
	uint8_t second_inode_bytes[REFFS_V4_INODE_MAX_LEN];
	size_t second_inode_length;
	char third_manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	struct reffs_v4_return_scope orphan_scope = { 0 };
	char second_manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	size_t found, combined_file_count, combined_obligation_count;
	size_t snapshot_grant_count;
	uint64_t next_grant_serial;
	char handle = 1;
	struct fixture f;
	bool linked, batch_linked, outcome_linked, created_visible;
	DIR *stream;
	struct dirent *entry;
	int file_dirfd;
	int backend_hold_fd;
	int orphan_fd;
	int second_file_fd;
	int third_file_fd;
	XDR xdr;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 0, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_open(&owner, f.backend,
							f.state, true,
							&directory, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope(
				 &owner, f.backend, f.state, &directory,
				 ".scope-test", &linked),
			 0);
	ck_assert(linked);

	memcpy(grant.store_id, owner.native.binding.store_id, 16);
	memcpy(grant.super_id, owner.native.binding.super_id, 16);
	memcpy(grant.file_id, owner.native.inode.file_id, 16);
	memset(grant.stateid, 4, 16);
	memset(grant.client_verifier, 5, 8);
	grant.inode_no = 17;
	grant.grant_serial = 8;
	grant.clientid = 9;
	grant.length = UINT64_MAX;
	grant.iomode = LAYOUTIOMODE4_READ;
	grant.encoding = FFV2_ENCODING_REPLICATED;
	layout.ffv2l_mirrors.ffv2l_mirrors_len = 1;
	layout.ffv2l_mirrors.ffv2l_mirrors_val = &mirror;
	mirror.ffv2m_encoding_type_data.ffv2etd_encoding =
		FFV2_ENCODING_REPLICATED;
	mirror.ffv2m_encoding_type_data.ffv2_encoding_type_data4_u
		.ffv2etd_replicated_protection.ffv2dp_data = 1;
	mirror.ffv2m_striping = FFV2_STRIPING_DENSE;
	mirror.ffv2m_striping_unit_size = 4096;
	mirror.ffv2m_client_id = 1;
	mirror.ffv2m_checksum_algorithm = CHECKSUM_ALG_CRC32;
	mirror.ffv2m_stripes.ffv2m_stripes_len = 1;
	mirror.ffv2m_stripes.ffv2m_stripes_val = &stripe;
	stripe.ffv2s_data_servers.ffv2s_data_servers_len = 1;
	stripe.ffv2s_data_servers.ffv2s_data_servers_val = &server;
	for (unsigned int i = 0; i < 16; i++)
		server.ffv2ds_deviceid[i] = 0x40 + i;
	server.ffv2ds_efficiency = 1;
	server.ffv2ds_file_info.ffv2ds_file_info_len = 1;
	server.ffv2ds_file_info.ffv2ds_file_info_val = &info;
	server.ffv2ds_flags = FFV2_DS_FLAGS_ACTIVE;
	info.ffv2fi_stateid.seqid = 0; /* trusted member stateid */
	for (unsigned int i = 0; i < 12; i++)
		info.ffv2fi_stateid.other[i] = 0x24 + i;
	info.ffv2fi_fh_vers.nfs_fh4_len = 1;
	info.ffv2fi_fh_vers.nfs_fh4_val = &handle;
	xdrmem_create(&xdr, (char *)body, sizeof(body), XDR_ENCODE);
	ck_assert(xdr_ffv2_layout4(&xdr, &layout));
	grant.body_len = xdr_getpos(&xdr);
	xdr_destroy(&xdr);
	grant.body = body;
	bad_grant = grant;
	bad_grant.grant_serial = 99;
	bad_grant.body_len--;
	ck_assert_int_eq(reffs_v4_issued_layout_name(&bad_grant, bad_grant_name,
						     sizeof(bad_grant_name)),
			 0);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 directory.dirfd, ".grant-retained-bad",
				 &bad_grant, &linked),
			 0);
	ck_assert(linked);
	found = 777;
	memset(names, 0xa5, sizeof(names));
	memset(accepted, 0xa5, sizeof(accepted));
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 names, accepted, 16, &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 777);
	ck_assert_int_eq((unsigned char)names[0][0], 0xa5);
	ck_assert_int_eq(((unsigned char *)accepted)[0], 0xa5);
	ck_assert_int_eq(unlinkat(directory.dirfd, bad_grant_name, 0), 0);
	bad_grant.body_len++;
	bad_grant.encoding = FFV2_ENCODING_XOR_PARITY;
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 directory.dirfd, ".grant-retained-unsupported",
				 &bad_grant, &linked),
			 0);
	ck_assert(linked);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 names, accepted, 16, &found),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(found, 777);
	ck_assert_int_eq((unsigned char)names[0][0], 0xa5);
	ck_assert_int_eq(((unsigned char *)accepted)[0], 0xa5);
	ck_assert_int_eq(unlinkat(directory.dirfd, bad_grant_name, 0), 0);
	bad_grant.encoding = FFV2_ENCODING_REPLICATED;
	ck_assert_uint_eq(body[31], CHECKSUM_ALG_CRC32);
	body[31] = 0xff; /* unknown nonzero mirror checksum algorithm */
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&bad_grant),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(
				 directory.dirfd,
				 ".grant-retained-bad-checksum", &bad_grant,
				 &linked),
			 0);
	ck_assert(linked);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_inventory(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 names, accepted, 16, &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 777);
	ck_assert_int_eq((unsigned char)names[0][0], 0xa5);
	ck_assert_int_eq(((unsigned char *)accepted)[0], 0xa5);
	ck_assert_int_eq(unlinkat(directory.dirfd, bad_grant_name, 0), 0);
	body[31] = CHECKSUM_ALG_SHA256;
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&grant), 0);
	body[31] = CHECKSUM_ALG_CRC32;
	ck_assert_int_eq(reffs_v4_issued_layout_name(&grant, grant_name,
						     sizeof(grant_name)),
			 0);
	body[31] = 0xff;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-unknown-checksum", &grant, 16,
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	body[31] = CHECKSUM_ALG_CRC32;
	grant.body_len--;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-short-body", &grant, 16, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	grant.body_len++;
	grant.encoding = FFV2_ENCODING_XOR_PARITY;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-unsupported", &grant, 16, &linked),
			 -EOPNOTSUPP);
	ck_assert(!linked);
	grant.encoding = FFV2_ENCODING_REPLICATED;
	ck_assert_int_eq(fstatat(directory.dirfd, grant_name,
				 &(struct stat){ 0 }, AT_SYMLINK_NOFOLLOW),
			 -1);
	ck_assert_int_eq(errno, ENOENT);
	grant.file_id[0] ^= 1;
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-wrong", &grant, 16, &linked),
			 -EINVAL);
	ck_assert(!linked);
	grant.file_id[0] ^= 1;
	fail_grant_dir_sync_call = grant_dir_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-a", &grant, 16, &linked),
			 -EIO);
	ck_assert(linked);
	fail_grant_dir_sync_call = 0;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-a", &grant, 16, &linked),
			 0);
	ck_assert(!linked);
	found = 777;
	memset(obligations, 0xa5, sizeof(obligations));
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 1, &found),
			 0);
	ck_assert_uint_eq(found, 0);
	ck_assert_int_eq((unsigned char)obligations[0].batch_name[0], 0xa5);
	memcpy(proposed.store_id, grant.store_id, 16);
	memcpy(proposed.super_id, grant.super_id, 16);
	memcpy(proposed.file_id, grant.file_id, 16);
	memcpy(proposed.stateid, grant.stateid, 16);
	memcpy(proposed.client_verifier, grant.client_verifier, 8);
	proposed.inode_no = grant.inode_no;
	proposed.clientid = grant.clientid;
	proposed.layout_type = LAYOUT4_FLEX_FILES_V2;
	proposed.iomode = LAYOUTIOMODE4_READ;
	proposed.length = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-a", ".outcome-a", &proposed, raw_body,
				 sizeof(raw_body), 16, 4, &result,
				 &batch_linked, &outcome_linked),
			 0);
	ck_assert(batch_linked);
	ck_assert(outcome_linked);
	ck_assert_uint_eq(result.grant_serial, 8);
	ck_assert_uint_eq(result.receipt_count, 1);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 1, &found),
			 0);
	ck_assert_uint_eq(found, 1);
	ck_assert_str_eq(obligations[0].batch_name, result.batch_name);
	ck_assert_uint_eq(obligations[0].grant_serial, result.grant_serial);
	ck_assert_uint_eq(obligations[0].ordinal, 0);
	ck_assert_mem_eq(obligations[0].report.file_id, grant.file_id, 16);
	ck_assert_mem_eq(obligations[0].report.deviceid, server.ffv2ds_deviceid,
			 16);
	ck_assert_uint_eq(obligations[0].report.inode_no, grant.inode_no);
	ck_assert_uint_eq(obligations[0].report.offset, 0x0102030405060708ULL);
	ck_assert_uint_eq(obligations[0].report.status, 5);
	ck_assert_uint_eq(obligations[0].report.opnum, 83);
	memcpy(obligation_before, obligations, sizeof(obligation_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 0, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(obligations, obligation_before,
			 sizeof(obligation_before));
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-a", ".outcome-a", &proposed, raw_body,
				 sizeof(raw_body), 16, 4, &result,
				 &batch_linked, &outcome_linked),
			 0);
	ck_assert(!batch_linked);
	ck_assert(!outcome_linked);
	linked = true;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-limited", &grant, 1, &linked),
			 -E2BIG);
	ck_assert(!linked);
	before = result;
	proposed.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-wrong", ".outcome-wrong", &proposed,
				 raw_body, sizeof(raw_body), 16, 4, &result,
				 &batch_linked, &outcome_linked),
			 -EINVAL);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	proposed.file_id[0] ^= 1;
	ck_assert_int_eq(renameat(directory.dirfd, REFFS_V4_RETURN_SCOPE_NAME,
				  directory.dirfd, ".scope-hidden"),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-hidden", ".outcome-hidden", &proposed,
				 raw_body, sizeof(raw_body), 16, 4, &result,
				 &batch_linked, &outcome_linked),
			 -ENOENT);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	ck_assert_int_eq(renameat(directory.dirfd, ".scope-hidden",
				  directory.dirfd, REFFS_V4_RETURN_SCOPE_NAME),
			 0);
	grant.grant_serial = 9;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-b", &grant, 16, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_issued_layout_name(&grant, second_grant_name,
						     sizeof(second_grant_name)),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-limited", ".outcome-limited",
				 &proposed, raw_body, sizeof(raw_body), 16, 1,
				 &result, &batch_linked, &outcome_linked),
			 -ENOSPC);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-ambiguous", ".outcome-ambiguous",
				 &proposed, raw_body, sizeof(raw_body), 16, 4,
				 &result, &batch_linked, &outcome_linked),
			 -EEXIST);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	ck_assert_int_eq(unlinkat(directory.dirfd, second_grant_name, 0), 0);
	grant.stateid[0] ^= 1;
	proposed.stateid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-c", &grant, 16, &linked),
			 0);
	ck_assert(linked);
	fail_outcome_dir_sync_call = outcome_dir_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-c", ".outcome-c", &proposed, raw_body,
				 sizeof(raw_body), 16, 4, &result,
				 &batch_linked, &outcome_linked),
			 -EIO);
	ck_assert(batch_linked);
	ck_assert(outcome_linked);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	fail_outcome_dir_sync_call = 0;
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-c", ".outcome-c", &proposed, raw_body,
				 sizeof(raw_body), 16, 4, &result,
				 &batch_linked, &outcome_linked),
			 0);
	ck_assert(!batch_linked);
	ck_assert(!outcome_linked);
	ck_assert_str_ne(result.batch_name, before.batch_name);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 2, &found),
			 0);
	ck_assert_uint_eq(found, 2);
	ck_assert(!strcmp(obligations[0].batch_name, before.batch_name) ||
		  !strcmp(obligations[1].batch_name, before.batch_name));
	ck_assert(!strcmp(obligations[0].batch_name, result.batch_name) ||
		  !strcmp(obligations[1].batch_name, result.batch_name));
	ck_assert_uint_eq(obligations[0].ordinal, 0);
	ck_assert_uint_eq(obligations[1].ordinal, 0);
	for (size_t i = 0; i < found; i++) {
		uint64_t expected =
			!strcmp(obligations[i].batch_name, before.batch_name) ?
				before.grant_serial :
				result.grant_serial;

		ck_assert_uint_eq(obligations[i].grant_serial, expected);
	}
	memcpy(obligation_before, obligations, sizeof(obligation_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 1, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(obligations, obligation_before,
			 sizeof(obligation_before));
	grant.grant_serial = 10;
	grant.stateid[0] ^= 2;
	proposed.stateid[0] ^= 2;
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_offline(
				 &owner, f.backend, f.state, &directory,
				 ".grant-d", &grant, 16, &linked),
			 0);
	ck_assert(linked);
	memcpy(duplicate_body, raw_body, 4);
	duplicate_body[3] = 2;
	memcpy(duplicate_body + 4, raw_body + 4, sizeof(raw_body) - 8);
	memcpy(duplicate_body + sizeof(raw_body) - 4, raw_body + 4,
	       sizeof(raw_body) - 8);
	memcpy(duplicate_body + sizeof(duplicate_body) - 4,
	       raw_body + sizeof(raw_body) - 4, 4);
	ck_assert_int_eq(reffs_v4_return_directory_accept_offline(
				 &owner, f.backend, f.state, &directory,
				 ".report-d", ".outcome-d", &proposed,
				 duplicate_body, sizeof(duplicate_body), 16, 4,
				 &duplicated, &batch_linked, &outcome_linked),
			 0);
	ck_assert(batch_linked);
	ck_assert(outcome_linked);
	ck_assert_uint_eq(duplicated.receipt_count, 2);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 4, &found),
			 0);
	ck_assert_uint_eq(found, 4);
	{
		unsigned int repeated = 0;
		struct reffs_v4_ioerr_receipt first = { 0 };

		for (size_t i = 0; i < found; i++) {
			if (strcmp(obligations[i].batch_name,
				   duplicated.batch_name))
				continue;
			ck_assert_uint_eq(obligations[i].grant_serial,
					  duplicated.grant_serial);
			ck_assert_uint_eq(obligations[i].ordinal, repeated);
			if (!repeated)
				first = obligations[i].report;
			else
				ck_assert_mem_eq(&obligations[i].report, &first,
						 sizeof(first));
			repeated++;
		}
		ck_assert_uint_eq(repeated, 2);
	}
	memcpy(obligation_before, obligations, sizeof(obligation_before));
	ck_assert_int_eq(mkdirat(f.state_dirfd, file_child_name, 0700), 0);
	file_dirfd = openat(f.state_dirfd, file_child_name,
			    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(file_dirfd, 0);
	ck_assert_int_eq(renameat(f.state_dirfd, "inode", file_dirfd, "inode"),
			 0);
	ck_assert_int_eq(
		renameat(f.state_dirfd, "CURRENT", file_dirfd, "CURRENT"), 0);
	ck_assert_int_eq(renameat(f.state_dirfd, manifest_name, file_dirfd,
				  manifest_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_open(
				 &owner.native, f.backend, f.state, 17,
				 owner.native.inode.file_id, 0, &file_child),
			 0);
	found = 777;
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, &discovered, 1, &found),
		0);
	ck_assert_uint_eq(found, 1);
	ck_assert_int_eq(reffs_v4_return_directory_open_joined(
				 &owner.native, f.backend, f.state, &file_child,
				 &discovered, &joined),
			 0);
	memset(joined_obligations, 0xa5, sizeof(joined_obligations));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_joined(
				 &owner.native, f.backend, f.state, &file_child,
				 &discovered, &joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 joined_obligations, 4, &found),
			 0);
	ck_assert_uint_eq(found, 4);
	for (size_t i = 0; i < found; i++) {
		ck_assert_str_eq(joined_obligations[i].batch_name,
				 obligations[i].batch_name);
		ck_assert_uint_eq(joined_obligations[i].ordinal,
				  obligations[i].ordinal);
		ck_assert_uint_eq(joined_obligations[i].grant_serial,
				  obligations[i].grant_serial);
		ck_assert_uint_eq(joined_obligations[i].report.status,
				  obligations[i].report.status);
		ck_assert_mem_eq(joined_obligations[i].report.file_id,
				 obligations[i].report.file_id, 16);
	}
	memcpy(joined_before, joined_obligations, sizeof(joined_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_joined(
				 &owner.native, f.backend, f.state, &file_child,
				 &discovered, &joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 joined_obligations, 3, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(joined_obligations, joined_before,
			 sizeof(joined_before));
	memset(store_obligations, 0xa5, sizeof(store_obligations));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &owner.native, f.backend, f.state, 64, 2, 0,
				 16, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 store_obligations, 4, &found),
			 0);
	ck_assert_uint_eq(found, 4);
	for (size_t i = 0; i < found; i++) {
		ck_assert_uint_eq(store_obligations[i].scope.inode_no, 17);
		ck_assert_uint_eq(store_obligations[i].obligation.grant_serial,
				  joined_obligations[i].grant_serial);
		ck_assert_str_eq(store_obligations[i].obligation.batch_name,
				 joined_obligations[i].batch_name);
		ck_assert_uint_eq(store_obligations[i].obligation.ordinal,
				  joined_obligations[i].ordinal);
	}
	memcpy(store_before, store_obligations, sizeof(store_before));
	ck_assert_int_eq(mkdirat(f.state_dirfd, orphan_name, 0700), 0);
	orphan_fd = openat(f.state_dirfd, orphan_name,
			   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(orphan_fd, 0);
	memcpy(orphan_scope.store_id, owner.native.binding.store_id, 16);
	memcpy(orphan_scope.super_id, owner.native.binding.super_id, 16);
	memcpy(orphan_scope.state_id, owner.native.binding.state_id, 16);
	orphan_scope.file_id[0] = 0x52;
	orphan_scope.inode_no = 18;
	ck_assert_int_eq(
		reffs_v4_return_scope_publish_at(orphan_fd, ".orphan-scope",
						 &orphan_scope, &linked),
		0);
	ck_assert(linked);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &owner.native, f.backend, f.state, 64, 2, 0,
				 16, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 store_obligations, 4, &found),
			 -ENOENT);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(store_obligations, store_before, sizeof(store_before));
	ck_assert_int_eq(unlinkat(orphan_fd, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(close(orphan_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, orphan_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(mkdirat(f.state_dirfd, second_file_name, 0700), 0);
	second_file_fd =
		openat(f.state_dirfd, second_file_name,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(second_file_fd, 0);
	put_empty_file_child_root(second_file_fd, &owner.native.binding, 18,
				  0x52, 0x62, 4096, CHECKSUM_ALG_CRC32,
				  second_manifest_name);
	ck_assert_int_eq(reffs_v4_retained_file_child_open(
				 &owner.native, f.backend, f.state, 18,
				 orphan_scope.file_id, 0, &second_file_child),
			 0);
	second_scope_owner.native = owner.native;
	second_scope_owner.native.inode = second_file_child.inode;
	second_scope_owner.manifest = second_file_child.manifest;
	ck_assert_int_eq(mkdirat(f.state_dirfd, orphan_name, 0700), 0);
	orphan_fd = openat(f.state_dirfd, orphan_name,
			   O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(orphan_fd, 0);
	ck_assert_int_eq(reffs_v4_return_directory_open(
				 &second_scope_owner, f.backend, f.state, false,
				 &second_scope_directory, &created_visible),
			 0);
	ck_assert(!created_visible);
	linked = true;
	ck_assert_int_ne(reffs_v4_return_directory_publish_scope_file_offline(
				 &owner.native, f.backend, f.state, &file_child,
				 &second_scope_directory, ".second-scope",
				 &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(
		faccessat(orphan_fd, REFFS_V4_RETURN_SCOPE_NAME, F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope_file_offline(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &second_scope_directory,
				 ".second-scope", &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope_file_offline(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &second_scope_directory,
				 ".second-scope", &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(
		reffs_v4_return_directory_close(&second_scope_directory), 0);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 0);
	ck_assert_uint_eq(found, 2);
	ck_assert_str_eq(file_children[0].name, file_child_name);
	ck_assert_str_eq(file_children[1].name, second_file_name);
	ck_assert_uint_eq(file_children[0].inode_no, 17);
	ck_assert_uint_eq(file_children[1].inode_no, 18);
	ck_assert_mem_eq(file_children[0].manifest_id,
			 owner.manifest->manifest_id, 16);
	ck_assert_mem_eq(file_children[1].manifest_id,
			 second_file_child.manifest->manifest_id, 16);
	ck_assert_uint_eq(file_children[0].manifest_sequence, 1);
	ck_assert_uint_eq(file_children[1].manifest_sequence, 1);
	ck_assert_uint_eq(file_children[0].high_water, 0);
	ck_assert_uint_eq(file_children[1].high_water, 0);
	ck_assert_uint_eq(file_children[0].nominal_stride, 4096);
	ck_assert_uint_eq(file_children[1].nominal_stride, 4096);
	ck_assert_uint_eq(file_children[0].checksum_algorithm,
			  CHECKSUM_ALG_CRC32);
	ck_assert_uint_eq(file_children[1].checksum_algorithm,
			  CHECKSUM_ALG_CRC32);
	memcpy(file_before, file_children, sizeof(file_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 1, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_discover_store(
				 &owner.native, f.backend, f.state, 64,
				 store_children, 2, &found),
			 0);
	ck_assert_uint_eq(found, 2);
	ck_assert_str_eq(store_children[0].name, directory.name);
	ck_assert_str_eq(store_children[1].name, orphan_name);
	second_file_grant = grant;
	second_file_grant.file_id[0] = 0x52;
	second_file_grant.inode_no = 18;
	second_file_grant.grant_serial = 11;
	ck_assert_int_eq(reffs_v4_issued_layout_name(
				 &second_file_grant, second_file_grant_name,
				 sizeof(second_file_grant_name)),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_open_joined(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &store_children[1],
				 &second_joined),
			 0);
	linked = true;
	ck_assert_int_ne(reffs_v4_return_directory_publish_grant_joined_offline(
				 &owner.native, f.backend, f.state, &file_child,
				 &store_children[1], &second_joined,
				 ".second-grant", &second_file_grant, 16,
				 &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(orphan_fd, second_file_grant_name, F_OK, 0),
			 -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_joined_offline(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &store_children[1],
				 &second_joined, ".second-grant",
				 &second_file_grant, 16, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_joined_offline(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &store_children[1],
				 &second_joined, ".second-grant",
				 &second_file_grant, 16, &linked),
			 0);
	ck_assert(!linked);
	next_grant_serial = 777;
	ck_assert_int_ne(reffs_v4_return_directory_next_grant_serial_joined(
				 &owner.native, f.backend, f.state, &file_child,
				 &store_children[1], &second_joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, 4,
				 &next_grant_serial),
			 0);
	ck_assert_uint_eq(next_grant_serial, 777);
	ck_assert_int_eq(reffs_v4_return_directory_next_grant_serial_joined(
				 &owner.native, f.backend, f.state, &file_child,
				 &discovered, &joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, 1,
				 &next_grant_serial),
			 -ENOSPC);
	ck_assert_uint_eq(next_grant_serial, 777);
	ck_assert_int_eq(reffs_v4_return_directory_next_grant_serial_joined(
				 &owner.native, f.backend, f.state, &file_child,
				 &discovered, &joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, 4,
				 &next_grant_serial),
			 0);
	ck_assert_uint_eq(next_grant_serial, 11);
	ck_assert_int_eq(reffs_v4_return_directory_next_grant_serial_joined(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &store_children[1],
				 &second_joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, 4,
				 &next_grant_serial),
			 0);
	ck_assert_uint_eq(next_grant_serial, 12);
	max_serial_grant = second_file_grant;
	max_serial_grant.grant_serial = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_issued_layout_name(
				 &max_serial_grant, max_serial_grant_name,
				 sizeof(max_serial_grant_name)),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_publish_grant_joined_offline(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &store_children[1],
				 &second_joined, ".max-serial-grant",
				 &max_serial_grant, 16, &linked),
			 0);
	ck_assert(linked);
	next_grant_serial = 777;
	ck_assert_int_eq(reffs_v4_return_directory_next_grant_serial_joined(
				 &owner.native, f.backend, f.state,
				 &second_file_child, &store_children[1],
				 &second_joined, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, 4,
				 &next_grant_serial),
			 -EOVERFLOW);
	ck_assert_uint_eq(next_grant_serial, 777);
	ck_assert_int_eq(unlinkat(orphan_fd, max_serial_grant_name, 0), 0);
	second_file_proposed = proposed;
	second_file_proposed.file_id[0] = 0x52;
	second_file_proposed.inode_no = 18;
	memcpy(second_file_proposed.stateid, second_file_grant.stateid, 16);
	memset(&second_acceptance, 0xa5, sizeof(second_acceptance));
	second_before = second_acceptance;
	ck_assert_int_ne(reffs_v4_return_directory_accept_joined_offline(
				 &owner.native, f.backend, f.state, &file_child,
				 &store_children[1], &second_joined,
				 ".second-report", ".second-outcome",
				 &second_file_proposed, raw_body,
				 sizeof(raw_body), 16, 4, &second_acceptance,
				 &batch_linked, &outcome_linked),
			 0);
	ck_assert_mem_eq(&second_acceptance, &second_before,
			 sizeof(second_before));
	ck_assert(!batch_linked);
	ck_assert(!outcome_linked);
	ck_assert_int_eq(
		reffs_v4_return_directory_accept_joined_offline(
			&owner.native, f.backend, f.state, &second_file_child,
			&store_children[1], &second_joined, ".second-report",
			".second-outcome", &second_file_proposed, raw_body,
			sizeof(raw_body), 16, 4, &second_acceptance,
			&batch_linked, &outcome_linked),
		0);
	ck_assert(batch_linked);
	ck_assert(outcome_linked);
	ck_assert_uint_eq(second_acceptance.grant_serial,
			  second_file_grant.grant_serial);
	ck_assert_uint_eq(second_acceptance.receipt_count, 1);
	memcpy(second_file_batch_name, second_acceptance.batch_name,
	       sizeof(second_file_batch_name));
	ck_assert_int_eq(reffs_v4_return_outcome_name(second_file_batch_name,
						      second_file_outcome_name),
			 0);
	ck_assert_int_eq(
		reffs_v4_return_outcome_read_at(
			orphan_fd, second_file_outcome_name,
			second_file_grant.store_id, second_file_grant.super_id,
			second_file_grant.file_id, second_file_grant.inode_no,
			REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
			&second_file_batch, second_file_seals,
			sizeof(second_file_seals), &second_file_receipt, 1),
		0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(
				 &second_file_receipt, second_file_receipt_name,
				 sizeof(second_file_receipt_name)),
			 0);
	ck_assert_int_eq(
		reffs_v4_return_directory_accept_joined_offline(
			&owner.native, f.backend, f.state, &second_file_child,
			&store_children[1], &second_joined, ".second-report",
			".second-outcome", &second_file_proposed, raw_body,
			sizeof(raw_body), 16, 4, &second_acceptance,
			&batch_linked, &outcome_linked),
		0);
	ck_assert(!batch_linked);
	ck_assert(!outcome_linked);
	ck_assert_str_eq(second_acceptance.batch_name, second_file_batch_name);
	memset(cold_grants, 0xa5, sizeof(cold_grants));
	memset(cold_grant_bodies, 0xa5, sizeof(cold_grant_bodies));
	memcpy(cold_grants_before, cold_grants, sizeof(cold_grants));
	memcpy(cold_grant_bodies_before, cold_grant_bodies,
	       sizeof(cold_grant_bodies));
	found = 777;
	ck_assert_int_eq(reffs_v4_store_grants_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, cold_grants, 3,
				 cold_grant_bodies,
				 3 * REFFS_V4_ISSUED_LAYOUT_MAX_BODY, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(cold_grants, cold_grants_before, sizeof(cold_grants));
	ck_assert_mem_eq(cold_grant_bodies, cold_grant_bodies_before,
			 sizeof(cold_grant_bodies));
	ck_assert_int_eq(reffs_v4_store_grants_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 &found),
			 0);
	ck_assert_uint_eq(found, 4);
	for (size_t i = 0; i < found; i++) {
		ck_assert_ptr_eq(cold_grants[i].grant.body,
				 cold_grant_bodies +
					 i * REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
		ck_assert_uint_eq(cold_grants[i].grant.body_len,
				  grant.body_len);
		ck_assert_mem_eq(cold_grants[i].grant.body, body,
				 grant.body_len);
		ck_assert_uint_eq(cold_grants[i].scope.inode_no,
				  i == 3 ? 18 : 17);
		ck_assert_uint_eq(cold_grants[i].grant.inode_no,
				  cold_grants[i].scope.inode_no);
		ck_assert_uint_eq(cold_grants[i].grant.grant_serial, 8 + i);
		ck_assert_mem_eq(cold_grants[i].grant.file_id,
				 cold_grants[i].scope.file_id, 16);
	}
	memcpy(cold_grants_before, cold_grants, sizeof(cold_grants));
	memcpy(cold_grant_bodies_before, cold_grant_bodies,
	       sizeof(cold_grant_bodies));
	ck_assert_int_eq(renameat(orphan_fd, second_file_grant_name, orphan_fd,
				  ".grant-held"),
			 0);
	found = 777;
	ck_assert_int_ne(reffs_v4_store_grants_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 &found),
			 0);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(cold_grants, cold_grants_before, sizeof(cold_grants));
	ck_assert_mem_eq(cold_grant_bodies, cold_grant_bodies_before,
			 sizeof(cold_grant_bodies));
	ck_assert_int_eq(renameat(orphan_fd, ".grant-held", orphan_fd,
				  second_file_grant_name),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_close(&second_joined), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_close(&second_file_child),
			 0);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &owner.native, f.backend, f.state, 64, 2, 0,
				 16, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 store_obligations, 5, &found),
			 0);
	ck_assert_uint_eq(found, 5);
	ck_assert_mem_eq(store_obligations, store_before,
			 4 * sizeof(*store_before));
	ck_assert_uint_eq(store_obligations[4].scope.inode_no, 18);
	ck_assert_uint_eq(store_obligations[4].obligation.grant_serial,
			  second_file_grant.grant_serial);
	ck_assert_mem_eq(store_obligations[4].obligation.report.file_id,
			 second_file_grant.file_id, 16);
	ck_assert_str_eq(store_obligations[4].obligation.batch_name,
			 second_file_batch_name);
	memcpy(store_before, store_obligations, sizeof(store_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &owner.native, f.backend, f.state, 64, 2, 0,
				 16, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 store_obligations, 4, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(store_obligations, store_before, sizeof(store_before));
	ck_assert_int_eq(renameat(second_file_fd, "CURRENT", second_file_fd,
				  ".held-current"),
			 0);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &owner.native, f.backend, f.state, 64, 2, 0,
				 16, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 store_obligations, 5, &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(store_obligations, store_before, sizeof(store_before));
	ck_assert_int_eq(renameat(second_file_fd, ".held-current",
				  second_file_fd, "CURRENT"),
			 0);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 0);
	ck_assert_uint_eq(found, 2);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	ck_assert_int_eq(reffs_v4_inode_read_at(second_file_fd, "inode",
						owner.native.binding.store_id,
						owner.native.binding.super_id,
						18, &second_inode),
			 0);
	second_inode.phase = REFFS_V4_INODE_PREPARING;
	ck_assert_int_eq(reffs_v4_inode_encode(&second_inode,
					       second_inode_bytes,
					       sizeof(second_inode_bytes),
					       &second_inode_length),
			 0);
	put_file_at(second_file_fd, "inode", second_inode_bytes,
		    second_inode_length);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 -EAGAIN);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	second_inode.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_inode_encode(&second_inode,
					       second_inode_bytes,
					       sizeof(second_inode_bytes),
					       &second_inode_length),
			 0);
	put_file_at(second_file_fd, "inode", second_inode_bytes,
		    second_inode_length);
	second_inode.file_id[0] = 0x53;
	ck_assert_int_eq(reffs_v4_inode_encode(&second_inode,
					       second_inode_bytes,
					       sizeof(second_inode_bytes),
					       &second_inode_length),
			 0);
	put_file_at(second_file_fd, "inode", second_inode_bytes,
		    second_inode_length);
	found = 777;
	ck_assert_int_ne(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 0);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	second_inode.file_id[0] = 0x52;
	ck_assert_int_eq(reffs_v4_inode_encode(&second_inode,
					       second_inode_bytes,
					       sizeof(second_inode_bytes),
					       &second_inode_length),
			 0);
	put_file_at(second_file_fd, "inode", second_inode_bytes,
		    second_inode_length);
	put_file_at(f.state_dirfd, "CURRENT", (const uint8_t *)"x", 1);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	ck_assert_int_eq(unlinkat(f.state_dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(
		mkdirat(f.state_dirfd,
			"file-0000000000000013-5300000000000000000000000000000A",
			0700),
		0);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 file_children, 2, &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(file_children, file_before, sizeof(file_before));
	ck_assert_int_eq(
		unlinkat(
			f.state_dirfd,
			"file-0000000000000013-5300000000000000000000000000000A",
			AT_REMOVEDIR),
		0);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations_store(
				 &owner.native, f.backend, f.state, 64, 2, 0,
				 16, REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 store_obligations, 5, &found),
			 0);
	ck_assert_uint_eq(found, 5);
	ck_assert_mem_eq(store_obligations, store_before, sizeof(store_before));
	memset(combined_files, 0xa5, sizeof(combined_files));
	memset(combined_obligations, 0xa5, sizeof(combined_obligations));
	combined_file_count = 777;
	combined_obligation_count = 777;
	ck_assert_int_eq(reffs_v4_store_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count),
			 0);
	ck_assert_uint_eq(combined_file_count, 2);
	ck_assert_uint_eq(combined_obligation_count, 5);
	ck_assert_str_eq(combined_files[0].name, file_child_name);
	ck_assert_str_eq(combined_files[1].name, second_file_name);
	ck_assert_mem_eq(combined_files[0].manifest_id,
			 file_children[0].manifest_id, 16);
	ck_assert_mem_eq(combined_files[1].manifest_id,
			 file_children[1].manifest_id, 16);
	ck_assert_uint_eq(combined_files[0].nominal_stride, 4096);
	ck_assert_uint_eq(combined_files[1].checksum_algorithm,
			  CHECKSUM_ALG_CRC32);
	ck_assert_mem_eq(combined_obligations, store_before,
			 sizeof(store_before));
	memcpy(combined_files_before, combined_files,
	       sizeof(combined_files_before));
	memcpy(combined_obligations_before, combined_obligations,
	       sizeof(combined_obligations_before));
	memcpy(cold_grants_before, cold_grants, sizeof(cold_grants));
	memcpy(cold_grant_bodies_before, cold_grant_bodies,
	       sizeof(cold_grant_bodies));
	combined_file_count = 777;
	combined_obligation_count = 777;
	snapshot_grant_count = 777;
	ck_assert_int_eq(
		reffs_v4_store_cold_inventory(
			&owner.native, f.backend, f.state, &cold_limits,
			combined_files, 3, &combined_file_count,
			(struct reffs_v4_store_obligation *)combined_files, 1,
			&combined_obligation_count),
		-EINVAL);
	ck_assert_int_eq(reffs_v4_store_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 (size_t *)combined_files, combined_obligations,
				 5, &combined_obligation_count),
			 -EINVAL);
	ck_assert_int_eq(
		reffs_v4_store_grants_cold_inventory(
			&owner.native, f.backend, f.state, &cold_limits,
			(struct reffs_v4_store_grant *)cold_grant_bodies, 4,
			cold_grant_bodies, sizeof(cold_grant_bodies),
			&snapshot_grant_count),
		-EINVAL);
	ck_assert_int_eq(reffs_v4_store_grants_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 (size_t *)cold_grants),
			 -EINVAL);
	ck_assert_int_eq(
		reffs_v4_store_cold_snapshot(
			&owner.native, f.backend, f.state, &cold_limits,
			combined_files, 3, &combined_file_count,
			(struct reffs_v4_store_obligation *)combined_files, 5,
			&combined_obligation_count, cold_grants, 4,
			cold_grant_bodies, sizeof(cold_grant_bodies),
			&snapshot_grant_count),
		-EINVAL);
	ck_assert_int_eq(
		reffs_v4_store_cold_snapshot(
			&owner.native, f.backend, f.state, &cold_limits,
			combined_files, 3, &combined_file_count,
			combined_obligations, 5, &combined_obligation_count,
			(struct reffs_v4_store_grant *)cold_grant_bodies, 4,
			cold_grant_bodies, sizeof(cold_grant_bodies),
			&snapshot_grant_count),
		-EINVAL);
	ck_assert_int_eq(reffs_v4_store_cold_snapshot(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 (size_t *)combined_files, combined_obligations,
				 5, &combined_obligation_count, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 &snapshot_grant_count),
			 -EINVAL);
	ck_assert_uint_eq(combined_file_count, 777);
	ck_assert_uint_eq(combined_obligation_count, 777);
	ck_assert_uint_eq(snapshot_grant_count, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	ck_assert_mem_eq(cold_grants, cold_grants_before,
			 sizeof(cold_grants_before));
	ck_assert_mem_eq(cold_grant_bodies, cold_grant_bodies_before,
			 sizeof(cold_grant_bodies_before));
	ck_assert_int_eq(reffs_v4_store_cold_snapshot(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count, cold_grants, 3,
				 cold_grant_bodies,
				 3 * REFFS_V4_ISSUED_LAYOUT_MAX_BODY,
				 &snapshot_grant_count),
			 -ENOSPC);
	ck_assert_uint_eq(combined_file_count, 777);
	ck_assert_uint_eq(combined_obligation_count, 777);
	ck_assert_uint_eq(snapshot_grant_count, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	ck_assert_mem_eq(cold_grants, cold_grants_before,
			 sizeof(cold_grants_before));
	ck_assert_mem_eq(cold_grant_bodies, cold_grant_bodies_before,
			 sizeof(cold_grant_bodies_before));
	ck_assert_int_eq(reffs_v4_store_cold_snapshot(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 &snapshot_grant_count),
			 0);
	ck_assert_uint_eq(combined_file_count, 2);
	ck_assert_uint_eq(combined_obligation_count, 5);
	ck_assert_uint_eq(snapshot_grant_count, 4);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	for (size_t i = 0; i < snapshot_grant_count; i++) {
		ck_assert_uint_eq(cold_grants[i].grant.grant_serial, 8 + i);
		ck_assert_ptr_eq(cold_grants[i].grant.body,
				 cold_grant_bodies +
					 i * REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
		ck_assert_mem_eq(cold_grants[i].grant.body, body,
				 grant.body_len);
	}
	memcpy(cold_grants_before, cold_grants, sizeof(cold_grants_before));
	memcpy(cold_grant_bodies_before, cold_grant_bodies,
	       sizeof(cold_grant_bodies_before));
	backend_hold_fd = open(f.backend,
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(backend_hold_fd, 0);
	ck_assert_int_eq(renameat(orphan_fd, second_file_grant_name,
				  backend_hold_fd, ".accepted-grant-held"),
			 0);
	combined_file_count = 777;
	combined_obligation_count = 777;
	snapshot_grant_count = 777;
	ck_assert_int_eq(reffs_v4_store_cold_snapshot(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 &snapshot_grant_count),
			 -ENOENT);
	ck_assert_uint_eq(combined_file_count, 777);
	ck_assert_uint_eq(combined_obligation_count, 777);
	ck_assert_uint_eq(snapshot_grant_count, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	ck_assert_mem_eq(cold_grants, cold_grants_before,
			 sizeof(cold_grants_before));
	ck_assert_mem_eq(cold_grant_bodies, cold_grant_bodies_before,
			 sizeof(cold_grant_bodies_before));
	ck_assert_int_eq(renameat(backend_hold_fd, ".accepted-grant-held",
				  orphan_fd, second_file_grant_name),
			 0);
	ck_assert_int_eq(close(backend_hold_fd), 0);
	ck_assert_int_eq(reffs_v4_store_cold_snapshot(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count, cold_grants, 4,
				 cold_grant_bodies, sizeof(cold_grant_bodies),
				 &snapshot_grant_count),
			 0);
	ck_assert_uint_eq(combined_file_count, 2);
	ck_assert_uint_eq(combined_obligation_count, 5);
	ck_assert_uint_eq(snapshot_grant_count, 4);
	ck_assert_int_eq(
		mkdirat(f.state_dirfd,
			"file-0000000000000013-53000000000000000000000000000000",
			0700),
		0);
	combined_file_count = 777;
	combined_obligation_count = 777;
	ck_assert_int_ne(reffs_v4_store_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count),
			 0);
	ck_assert_uint_eq(combined_file_count, 777);
	ck_assert_uint_eq(combined_obligation_count, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	ck_assert_int_eq(
		unlinkat(
			f.state_dirfd,
			"file-0000000000000013-53000000000000000000000000000000",
			AT_REMOVEDIR),
		0);
	ck_assert_int_eq(renameat(orphan_fd, REFFS_V4_RETURN_SCOPE_NAME,
				  orphan_fd, ".scope-held"),
			 0);
	combined_file_count = 777;
	combined_obligation_count = 777;
	ck_assert_int_ne(reffs_v4_store_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count),
			 0);
	ck_assert_uint_eq(combined_file_count, 777);
	ck_assert_uint_eq(combined_obligation_count, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	ck_assert_int_eq(renameat(orphan_fd, ".scope-held", orphan_fd,
				  REFFS_V4_RETURN_SCOPE_NAME),
			 0);
	third_preparing = second_inode;
	third_preparing.phase = REFFS_V4_INODE_PREPARING;
	third_preparing.revision = 1;
	third_preparing.inode_no = 19;
	third_preparing.file_id[0] = 0x53;
	memcpy(third_manifest.store_id, third_preparing.store_id, 16);
	memcpy(third_manifest.super_id, third_preparing.super_id, 16);
	memcpy(third_manifest.file_id, third_preparing.file_id, 16);
	third_manifest.manifest_id[0] = 0x63;
	third_manifest.inode_no = 19;
	third_manifest.sequence = 1;
	third_manifest.nominal_stride = 4096;
	third_manifest.checksum_algorithm = 1;
	ck_assert_int_eq(reffs_v4_retained_file_child_publish_empty_offline(
				 &owner.native, f.backend, f.state,
				 &third_preparing, &third_manifest,
				 &created_visible, &created_child),
			 0);
	ck_assert(created_visible);
	ck_assert_str_eq(created_child.name, third_file_name);
	ck_assert_uint_eq(created_child.inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(created_child.inode.inode_no, 19);
	created_before = created_child;
	created_visible = true;
	ck_assert_int_eq(reffs_v4_retained_file_child_publish_empty_offline(
				 &owner.native, f.backend, f.state,
				 &third_preparing, &third_manifest,
				 &created_visible, &created_child),
			 -EEXIST);
	ck_assert(!created_visible);
	ck_assert_mem_eq(&created_child, &created_before,
			 sizeof(created_before));
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 combined_files, 3, &found),
			 0);
	ck_assert_uint_eq(found, 3);
	ck_assert_str_eq(combined_files[2].name, third_file_name);
	memcpy(combined_files_before, combined_files,
	       sizeof(combined_files_before));
	ck_assert_int_eq(reffs_v4_retained_file_child_close(&created_child), 0);
	ck_assert_int_eq(
		reffs_v4_retained_manifest_name(third_manifest.manifest_id,
						third_manifest_name),
		0);
	third_file_fd = openat(f.state_dirfd, third_file_name,
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(third_file_fd, 0);
	ck_assert_int_eq(unlinkat(third_file_fd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(third_file_fd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(third_file_fd, third_manifest_name, 0), 0);
	ck_assert_int_eq(close(third_file_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, third_file_name, AT_REMOVEDIR),
			 0);
	third_preparing.inode_no = 17;
	third_manifest.inode_no = 17;
	ck_assert_int_eq(reffs_v4_retained_file_child_publish_empty_offline(
				 &owner.native, f.backend, f.state,
				 &third_preparing, &third_manifest,
				 &created_visible, &created_child),
			 0);
	ck_assert(created_visible);
	ck_assert_str_eq(created_child.name, reused_inode_file_name);
	found = 777;
	ck_assert_int_eq(reffs_v4_retained_file_discover_store(
				 &owner.native, f.backend, f.state, 64, 0,
				 combined_files, 3, &found),
			 -EBADMSG);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_int_eq(reffs_v4_retained_file_child_close(&created_child), 0);
	third_file_fd = openat(f.state_dirfd, reused_inode_file_name,
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(third_file_fd, 0);
	ck_assert_int_eq(unlinkat(third_file_fd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(third_file_fd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(third_file_fd, third_manifest_name, 0), 0);
	ck_assert_int_eq(close(third_file_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, reused_inode_file_name,
				  AT_REMOVEDIR),
			 0);
	third_preparing.inode_no = 20;
	third_preparing.file_id[0] = 0x54;
	third_manifest.inode_no = 20;
	third_manifest.file_id[0] = 0x54;
	third_manifest.manifest_id[0] = 0x64;
	created_before = created_child;
	fail_file_root_sync_call = file_root_sync_calls + 1;
	ck_assert_int_eq(reffs_v4_retained_file_child_publish_empty_offline(
				 &owner.native, f.backend, f.state,
				 &third_preparing, &third_manifest,
				 &created_visible, &created_child),
			 -EIO);
	ck_assert(created_visible);
	ck_assert_mem_eq(&created_child, &created_before,
			 sizeof(created_before));
	fail_file_root_sync_call = 0;
	ck_assert_int_eq(fstatat(f.state_dirfd, fourth_file_name,
				 &(struct stat){ 0 }, AT_SYMLINK_NOFOLLOW),
			 0);
	third_file_fd = openat(f.state_dirfd, fourth_file_name,
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(third_file_fd, 0);
	ck_assert_int_eq(fstatat(third_file_fd, "inode", &(struct stat){ 0 },
				 AT_SYMLINK_NOFOLLOW),
			 -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(close(third_file_fd), 0);
	combined_file_count = 777;
	combined_obligation_count = 777;
	ck_assert_int_ne(reffs_v4_store_cold_inventory(
				 &owner.native, f.backend, f.state,
				 &cold_limits, combined_files, 3,
				 &combined_file_count, combined_obligations, 5,
				 &combined_obligation_count),
			 0);
	ck_assert_uint_eq(combined_file_count, 777);
	ck_assert_uint_eq(combined_obligation_count, 777);
	ck_assert_mem_eq(combined_files, combined_files_before,
			 sizeof(combined_files_before));
	ck_assert_mem_eq(combined_obligations, combined_obligations_before,
			 sizeof(combined_obligations_before));
	ck_assert_int_eq(
		unlinkat(f.state_dirfd, fourth_file_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(unlinkat(orphan_fd, second_file_outcome_name, 0), 0);
	ck_assert_int_eq(unlinkat(orphan_fd, second_file_batch_name, 0), 0);
	ck_assert_int_eq(unlinkat(orphan_fd, second_file_receipt_name, 0), 0);
	ck_assert_int_eq(unlinkat(orphan_fd, second_file_grant_name, 0), 0);
	ck_assert_int_eq(unlinkat(orphan_fd, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(close(orphan_fd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, orphan_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(unlinkat(second_file_fd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(second_file_fd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(second_file_fd, second_manifest_name, 0), 0);
	ck_assert_int_eq(close(second_file_fd), 0);
	ck_assert_int_eq(
		unlinkat(f.state_dirfd, second_file_name, AT_REMOVEDIR), 0);
	found = 777;
	ck_assert_int_eq(reffs_v4_return_directory_obligations(
				 &owner, f.backend, f.state, &directory, 16,
				 REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
				 obligations, 3, &found),
			 -ENOSPC);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(obligations, obligation_before,
			 sizeof(obligation_before));
	ck_assert_int_eq(reffs_v4_return_outcome_name(before.batch_name,
						      outcome_name),
			 0);
	{
		int damaged_fd = openat(directory.dirfd, outcome_name,
					O_RDWR | O_CLOEXEC);
		uint8_t damaged;

		ck_assert_int_ge(damaged_fd, 0);
		ck_assert_int_eq(pread(damaged_fd, &damaged, 1, 0), 1);
		damaged ^= 1;
		ck_assert_int_eq(pwrite(damaged_fd, &damaged, 1, 0), 1);
		ck_assert_int_eq(close(damaged_fd), 0);
	}
	found = 777;
	ck_assert(reffs_v4_return_directory_obligations(
			  &owner, f.backend, f.state, &directory, 16,
			  REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32, obligations,
			  4, &found) < 0);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(obligations, obligation_before,
			 sizeof(obligation_before));

	found = 777;
	ck_assert(reffs_v4_return_directory_obligations_joined(
			  &owner.native, f.backend, f.state, &file_child,
			  &discovered, &joined, 16,
			  REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
			  joined_obligations, 4, &found) < 0);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(joined_obligations, joined_before,
			 sizeof(joined_before));
	found = 777;
	ck_assert(reffs_v4_return_directory_obligations_store(
			  &owner.native, f.backend, f.state, 64, 2, 0, 16,
			  REFFS_V4_IOERR_BATCH_FIXED_LEN + 32 * 32,
			  store_obligations, 4, &found) < 0);
	ck_assert_uint_eq(found, 777);
	ck_assert_mem_eq(store_obligations, store_before, sizeof(store_before));
	ck_assert_int_eq(reffs_v4_return_directory_close(&joined), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_close(&file_child), 0);
	ck_assert_int_eq(renameat(file_dirfd, "inode", f.state_dirfd, "inode"),
			 0);
	ck_assert_int_eq(
		renameat(file_dirfd, "CURRENT", f.state_dirfd, "CURRENT"), 0);
	ck_assert_int_eq(renameat(file_dirfd, manifest_name, f.state_dirfd,
				  manifest_name),
			 0);
	ck_assert_int_eq(close(file_dirfd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, file_child_name, AT_REMOVEDIR),
			 0);

	stream = fdopendir(dup(directory.dirfd));
	ck_assert_ptr_nonnull(stream);
	while ((entry = readdir(stream))) {
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		ck_assert_int_eq(unlinkat(directory.dirfd, entry->d_name, 0),
				 0);
	}
	ck_assert_int_eq(closedir(stream), 0);
	ck_assert_int_eq(reffs_v4_return_directory_close(&directory), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, directory.name, AT_REMOVEDIR),
			 0);
	ck_assert_int_eq(reffs_v4_retained_owner_close(&owner), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_return_directory_discovers_scoped_children)
{
	static const char other_name[] =
		"return-0000000000000012-52000000000000000000000000000000";
	struct reffs_v4_return_child children[2], before[2];
	struct reffs_v4_retained_owner owner;
	struct reffs_v4_return_directory selected;
	struct reffs_v4_return_scope other_scope;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t scope_bytes[REFFS_V4_RETURN_SCOPE_LEN];
	size_t count = 77;
	struct fixture f;
	bool linked;
	int other;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 0, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_open(&owner, f.backend,
							f.state, true,
							&selected, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope(
				 &owner, f.backend, f.state, &selected,
				 ".scope-test", &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(mkdirat(f.state_dirfd, other_name, 0700), 0);
	other = openat(f.state_dirfd, other_name,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(other, 0);
	memcpy(other_scope.store_id, owner.native.binding.store_id, 16);
	memcpy(other_scope.super_id, owner.native.binding.super_id, 16);
	memcpy(other_scope.state_id, owner.native.binding.state_id, 16);
	memset(other_scope.file_id, 0, 16);
	other_scope.file_id[0] = 0x52;
	other_scope.inode_no = 18;
	memset(children, 0xa5, sizeof(children));
	memcpy(before, children, sizeof(before));
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 2, &count),
		-ENOENT);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(children, before, sizeof(children));
	ck_assert_int_eq(reffs_v4_return_scope_publish_at(
				 other, ".other-scope", &other_scope, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 1, &count),
		-ENOSPC);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(children, before, sizeof(children));
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   1, children, 2, &count),
		-E2BIG);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(children, before, sizeof(children));
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 2, &count),
		0);
	ck_assert_uint_eq(count, 2);
	ck_assert_str_eq(children[0].name, selected.name);
	ck_assert_str_eq(children[1].name, other_name);
	ck_assert_uint_eq(children[0].scope.inode_no, 17);
	ck_assert_uint_eq(children[1].scope.inode_no, 18);
	ck_assert_uint_eq(children[1].scope.file_id[0], 0x52);
	ck_assert_mem_eq(children[1].scope.state_id,
			 owner.native.binding.state_id, 16);
	ck_assert_int_eq(mkdirat(f.state_dirfd, "return-malformed", 0700), 0);
	memcpy(before, children, sizeof(before));
	count = 77;
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 2, &count),
		-EBADMSG);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(children, before, sizeof(children));
	ck_assert_int_eq(
		unlinkat(f.state_dirfd, "return-malformed", AT_REMOVEDIR), 0);
	other_scope.state_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_return_scope_encode(&other_scope, scope_bytes), 0);
	put_file_at(other, REFFS_V4_RETURN_SCOPE_NAME, scope_bytes,
		    sizeof(scope_bytes));
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 2, &count),
		-EXDEV);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(children, before, sizeof(children));
	other_scope.state_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_return_scope_encode(&other_scope, scope_bytes), 0);
	put_file_at(other, REFFS_V4_RETURN_SCOPE_NAME, scope_bytes,
		    sizeof(scope_bytes));
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 2, &count),
		0);
	ck_assert_uint_eq(count, 2);
	count = 77;
	ck_assert_int_eq(unlinkat(other, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, children, 2, &count),
		-ENOENT);
	ck_assert_uint_eq(count, 77);
	ck_assert_mem_eq(children, before, sizeof(children));
	ck_assert_int_eq(close(other), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, other_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(
		unlinkat(selected.dirfd, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(reffs_v4_return_directory_close(&selected), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, selected.name, AT_REMOVEDIR),
			 0);
	ck_assert_int_eq(reffs_v4_retained_owner_close(&owner), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

START_TEST(native_retained_file_child_exact_join)
{
	static const char child_name[] =
		"file-0000000000000011-51000000000000000000000000000000";
	static const char wrong_name[] =
		"file-0000000000000011-52000000000000000000000000000000";
	struct reffs_v4_retained_file_child child, before;
	struct reffs_v4_retained_owner owner;
	struct reffs_v4_return_directory selected, joined, refused;
	struct reffs_v4_return_child discovered, altered;
	struct reffs_v4_return_scope changed_scope;
	char manifest_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char displaced[80];
	uint8_t wrong_id[16];
	uint8_t scope_bytes[REFFS_V4_RETURN_SCOPE_LEN];
	size_t found = 77;
	struct fixture f;
	bool linked;
	int dirfd;

	fixture_init(&f, true);
	make_enabled_empty_root(&f, manifest_name);
	ck_assert_int_eq(reffs_v4_retained_owner_open(f.backend, f.state,
						      "inode", 17, 0, &owner),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_open(&owner, f.backend,
							f.state, true,
							&selected, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_return_directory_publish_scope(
				 &owner, f.backend, f.state, &selected,
				 ".scope-test", &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(mkdirat(f.state_dirfd, child_name, 0700), 0);
	dirfd = openat(f.state_dirfd, child_name,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	ck_assert_int_eq(renameat(f.state_dirfd, "inode", dirfd, "inode"), 0);
	ck_assert_int_eq(renameat(f.state_dirfd, "CURRENT", dirfd, "CURRENT"),
			 0);
	ck_assert_int_eq(renameat(f.state_dirfd, manifest_name, dirfd,
				  manifest_name),
			 0);
	memset(&child, 0xa5, sizeof(child));
	before = child;
	memcpy(wrong_id, owner.native.inode.file_id, sizeof(wrong_id));
	wrong_id[0] ^= 3;
	ck_assert_int_eq(reffs_v4_retained_file_child_open(
				 &owner.native, f.backend, f.state, 17,
				 wrong_id, 0, &child),
			 -ENOENT);
	ck_assert_mem_eq(&child, &before, sizeof(child));
	ck_assert_int_eq(renameat(f.state_dirfd, child_name, f.state_dirfd,
				  wrong_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_open(
				 &owner.native, f.backend, f.state, 17,
				 wrong_id, 0, &child),
			 -EXDEV);
	ck_assert_mem_eq(&child, &before, sizeof(child));
	ck_assert_int_eq(renameat(f.state_dirfd, wrong_name, f.state_dirfd,
				  child_name),
			 0);
	ck_assert_int_eq(renameat(dirfd, "CURRENT", dirfd, ".held-current"), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_open(
				 &owner.native, f.backend, f.state, 17,
				 owner.native.inode.file_id, 0, &child),
			 -EBADMSG);
	ck_assert_mem_eq(&child, &before, sizeof(child));
	ck_assert_int_eq(renameat(dirfd, ".held-current", dirfd, "CURRENT"), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_open(
				 &owner.native, f.backend, f.state, 17,
				 owner.native.inode.file_id, 0, &child),
			 0);
	ck_assert_str_eq(child.name, child_name);
	ck_assert_uint_eq(child.inode.inode_no, 17);
	ck_assert_mem_eq(child.inode.file_id, owner.native.inode.file_id, 16);
	ck_assert_uint_eq(child.manifest->sequence, 1);
	ck_assert_int_eq(reffs_v4_retained_file_child_recheck(
				 &owner.native, f.backend, f.state, &child),
			 0);
	ck_assert_int_eq(
		reffs_v4_return_directory_discover(&owner, f.backend, f.state,
						   64, &discovered, 1, &found),
		0);
	ck_assert_uint_eq(found, 1);
	ck_assert_str_eq(discovered.name, selected.name);
	memset(&refused, 0xa5, sizeof(refused));
	altered = discovered;
	altered.scope.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_return_directory_open_joined(
				 &owner.native, f.backend, f.state, &child,
				 &altered, &refused),
			 -EXDEV);
	ck_assert_uint_eq((unsigned char)refused.name[0], 0xa5);
	altered = discovered;
	altered.name[7] = 'f';
	ck_assert_int_eq(reffs_v4_return_directory_open_joined(
				 &owner.native, f.backend, f.state, &child,
				 &altered, &refused),
			 -EXDEV);
	ck_assert_uint_eq((unsigned char)refused.name[0], 0xa5);
	ck_assert_int_eq(reffs_v4_return_directory_open_joined(
				 &owner.native, f.backend, f.state, &child,
				 &discovered, &joined),
			 0);
	ck_assert_str_eq(joined.name, selected.name);
	ck_assert_int_eq(reffs_v4_return_directory_recheck_joined(
				 &owner.native, f.backend, f.state, &child,
				 &discovered, &joined),
			 0);
	changed_scope = discovered.scope;
	changed_scope.state_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_return_scope_encode(&changed_scope, scope_bytes), 0);
	put_file_at(selected.dirfd, REFFS_V4_RETURN_SCOPE_NAME, scope_bytes,
		    sizeof(scope_bytes));
	ck_assert_int_eq(reffs_v4_return_directory_recheck_joined(
				 &owner.native, f.backend, f.state, &child,
				 &discovered, &joined),
			 -EXDEV);
	ck_assert_int_eq(reffs_v4_return_scope_encode(&discovered.scope,
						      scope_bytes),
			 0);
	put_file_at(selected.dirfd, REFFS_V4_RETURN_SCOPE_NAME, scope_bytes,
		    sizeof(scope_bytes));
	ck_assert_int_eq(reffs_v4_return_directory_recheck_joined(
				 &owner.native, f.backend, f.state, &child,
				 &discovered, &joined),
			 0);
	ck_assert_int_lt(snprintf(displaced, sizeof(displaced), "%s.moved",
				  selected.name),
			 (int)sizeof(displaced));
	ck_assert_int_eq(renameat(f.state_dirfd, selected.name, f.state_dirfd,
				  displaced),
			 0);
	ck_assert_int_eq(mkdirat(f.state_dirfd, selected.name, 0700), 0);
	ck_assert_int_eq(reffs_v4_return_directory_recheck_joined(
				 &owner.native, f.backend, f.state, &child,
				 &discovered, &joined),
			 -EXDEV);
	ck_assert_int_eq(unlinkat(f.state_dirfd, selected.name, AT_REMOVEDIR),
			 0);
	ck_assert_int_eq(renameat(f.state_dirfd, displaced, f.state_dirfd,
				  selected.name),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_recheck_joined(
				 &owner.native, f.backend, f.state, &child,
				 &discovered, &joined),
			 0);
	ck_assert_int_eq(reffs_v4_return_directory_close(&joined), 0);
	ck_assert_int_lt(snprintf(displaced, sizeof(displaced), "%s.moved",
				  child_name),
			 (int)sizeof(displaced));
	ck_assert_int_eq(renameat(f.state_dirfd, child_name, f.state_dirfd,
				  displaced),
			 0);
	ck_assert_int_eq(mkdirat(f.state_dirfd, child_name, 0700), 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_recheck(
				 &owner.native, f.backend, f.state, &child),
			 -EXDEV);
	ck_assert_int_eq(unlinkat(f.state_dirfd, child_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(renameat(f.state_dirfd, displaced, f.state_dirfd,
				  child_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_recheck(
				 &owner.native, f.backend, f.state, &child),
			 0);
	ck_assert_int_eq(reffs_v4_retained_file_child_close(&child), 0);
	ck_assert_int_eq(
		unlinkat(selected.dirfd, REFFS_V4_RETURN_SCOPE_NAME, 0), 0);
	ck_assert_int_eq(reffs_v4_return_directory_close(&selected), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, selected.name, AT_REMOVEDIR),
			 0);
	ck_assert_int_eq(renameat(dirfd, "inode", f.state_dirfd, "inode"), 0);
	ck_assert_int_eq(renameat(dirfd, "CURRENT", f.state_dirfd, "CURRENT"),
			 0);
	ck_assert_int_eq(renameat(dirfd, manifest_name, f.state_dirfd,
				  manifest_name),
			 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(unlinkat(f.state_dirfd, child_name, AT_REMOVEDIR), 0);
	ck_assert_int_eq(reffs_v4_retained_owner_close(&owner), 0);
	remove_empty_root(&f, manifest_name);
	fixture_fini(&f);
}
END_TEST

static Suite *suite(void)
{
	Suite *s = suite_create("V4 native root state binding");
	TCase *core = tcase_create("offline");
	TCase *join = tcase_create("selected_owner");

	tcase_add_test(core, native_binding_literal_codec_and_refusals);
	tcase_add_test(core, native_binding_preparing_publication_and_retry);
	tcase_add_test(core, native_binding_requires_v2_root_and_matching_pair);
	tcase_add_test(core, native_binding_postlink_sync_uncertainty);
	tcase_add_test(core,
		       native_binding_refuses_temp_conflict_and_damaged_final);
	tcase_add_test(core, native_binding_publish_rejects_enabled_phase);
	tcase_add_test(core, native_binding_cold_read_bounds_and_file_type);
	tcase_add_test(core, native_binding_empty_root_cold_inspection);
	tcase_add_test(core, native_binding_complete_retained_root_inspection);
	tcase_add_test(core, native_binding_enable_empty_and_exact_retry);
	tcase_add_test(core, native_binding_enable_refusals_before_visibility);
	tcase_add_test(core, native_binding_enable_sync_and_replace_cuts);
	tcase_add_test(core,
		       native_binding_enable_exact_temp_retry_and_conflict);
	tcase_add_test(core, native_binding_complete_offline_empty_transition);
	tcase_add_test(core, native_binding_held_root_offline_transition);
	tcase_add_test(core, native_binding_held_state_path_identity);
	tcase_add_test(core, native_root_owner_holds_lock_until_close);
	tcase_add_test(core, native_store_inventory_keeps_per_file_profile);
	tcase_add_test(core,
		       native_store_owner_survives_missing_selected_inode);
	tcase_add_test(core, native_root_owner_detects_state_path_replacement);
	tcase_add_test(core, native_root_owner_refuses_v1_without_publishing);
	tcase_add_test(
		core,
		native_root_owner_refuses_damaged_binding_and_releases_lock);
	tcase_add_test(core,
		       native_complete_root_refuses_object_longer_than_stride);
	tcase_add_test(core,
		       native_retained_read_batch_visible_hole_and_budget);
	tcase_add_test(core,
		       native_return_acceptance_held_owner_and_cold_outcome);
	tcase_add_test(core, native_return_directory_discovers_scoped_children);
	tcase_add_test(core, native_retained_file_child_exact_join);
	suite_add_tcase(s, core);
	tcase_add_test(join, native_owner_matches_selected_local_superblock);
	suite_add_tcase(s, join);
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
