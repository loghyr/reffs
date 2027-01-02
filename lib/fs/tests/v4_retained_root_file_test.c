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

#include <check.h>
#include <openssl/sha.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_retained_generation_file.h"
#include "reffs/v4_inode_codec.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_retained_root_file.h"

struct fixture {
	char path[64];
	char successor_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char generation_names[3][REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	int dirfd;
	struct reffs_v4_inode_record inode;
	uint8_t manifest[228];
	size_t manifest_length;
	uint8_t current[128];
};

static const char selected_name[] = "manifest-3132333435363738393a3b3c3d3e3f40";
static bool fail_file_sync, fail_directory_sync;
static struct fixture *mutate_inode_on_sync;
static unsigned int retained_file_sync_calls, retained_dir_sync_calls;
static unsigned int retained_file_sync_cut, retained_dir_sync_cut;

static void put_file(int dirfd, const char *name, const uint8_t *bytes,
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

static void assert_file_exact(int dirfd, const char *name,
			      const uint8_t *expected, size_t length)
{
	uint8_t bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
		      REFFS_V4_RETAINED_MANIFEST_ROW +
		      REFFS_V4_RETAINED_MANIFEST_SEAL];
	struct stat st;
	size_t done = 0;
	int fd;

	ck_assert_uint_le(length, sizeof(bytes));
	fd = openat(dirfd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(fstat(fd, &st), 0);
	ck_assert_int_eq(st.st_size, (off_t)length);
	while (done < length) {
		ssize_t n = read(fd, bytes + done, length - done);

		ck_assert_int_gt(n, 0);
		done += (size_t)n;
	}
	ck_assert_mem_eq(bytes, expected, length);
	ck_assert_int_eq(close(fd), 0);
}

static void put_inode(struct fixture *f)
{
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t length = 0;

	ck_assert_int_eq(reffs_v4_inode_encode(&f->inode, bytes, sizeof(bytes),
					       &length),
			 0);
	put_file(f->dirfd, "inode", bytes, length);
}

int reffs_v4_inode_sync_file(int fd)
{
	if (mutate_inode_on_sync) {
		mutate_inode_on_sync->inode.revision++;
		put_inode(mutate_inode_on_sync);
		mutate_inode_on_sync = NULL;
	}
	if (fail_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_inode_sync_directory(int dirfd)
{
	if (fail_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_retained_sync_file(int fd)
{
	retained_file_sync_calls++;
	if (retained_file_sync_calls == retained_file_sync_cut) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_retained_sync_directory(int dirfd)
{
	retained_dir_sync_calls++;
	if (retained_dir_sync_calls == retained_dir_sync_cut) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static void fixture_init(struct fixture *f, uint16_t phase)
{
	struct reffs_v4_retained_manifest *manifest;
	struct reffs_v4_retained_current current = { 0 };
	size_t length = 0;

	memset(f, 0, sizeof(*f));
	fail_file_sync = false;
	fail_directory_sync = false;
	mutate_inode_on_sync = NULL;
	retained_file_sync_calls = 0;
	retained_dir_sync_calls = 0;
	retained_file_sync_cut = 0;
	retained_dir_sync_cut = 0;
	strcpy(f->path, "/tmp/reffs-v4-retained-root-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->path));
	f->dirfd = open(f->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f->dirfd, 0);
	for (size_t i = 0; i < 16; i++) {
		f->inode.store_id[i] = i + 1;
		f->inode.super_id[i] = i + 17;
		f->inode.file_id[i] = i + 33;
		current.manifest_id[i] = i + 49;
	}
	f->inode.inode_no = 17;
	f->inode.revision = 1;
	f->inode.phase = phase;
	f->inode.metadata.nlink = 1;
	f->inode.metadata.mode = S_IFREG | 0600;
	manifest = calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));
	ck_assert_ptr_nonnull(manifest);
	memcpy(manifest->store_id, f->inode.store_id, 16);
	memcpy(manifest->super_id, f->inode.super_id, 16);
	memcpy(manifest->file_id, f->inode.file_id, 16);
	memcpy(manifest->manifest_id, current.manifest_id, 16);
	manifest->inode_no = f->inode.inode_no;
	manifest->sequence = 2;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	manifest->high_water = 1;
	manifest->count = 1;
	manifest->rows[0].visible_id[0] = 1;
	manifest->rows[0].visible_phase = 3;
	manifest->rows[0].guard_generation = 5;
	manifest->rows[0].guard_writer = 10;
	ck_assert_int_eq(
		reffs_v4_retained_manifest_encode(manifest, f->manifest,
						  sizeof(f->manifest), &length),
		0);
	ck_assert_uint_eq(length, sizeof(f->manifest));
	f->manifest_length = length;
	memcpy(current.store_id, f->inode.store_id, 16);
	memcpy(current.file_id, f->inode.file_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(f->manifest, sizeof(f->manifest),
				     current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f->current),
			 0);
	free(manifest);
	put_inode(f);
	put_file(f->dirfd, "CURRENT", f->current, sizeof(f->current));
	put_file(f->dirfd, "manifest-1", f->manifest, f->manifest_length);
}

static void fixture_empty(struct fixture *f)
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest));
	struct reffs_v4_retained_current current;

	ck_assert_ptr_nonnull(manifest);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 f->current, sizeof(f->current), &current),
			 0);
	memcpy(manifest->store_id, f->inode.store_id, 16);
	memcpy(manifest->super_id, f->inode.super_id, 16);
	memcpy(manifest->file_id, f->inode.file_id, 16);
	memcpy(manifest->manifest_id, current.manifest_id, 16);
	manifest->inode_no = f->inode.inode_no;
	manifest->sequence = current.sequence;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, f->manifest, sizeof(f->manifest),
				 &f->manifest_length),
			 0);
	ck_assert_uint_eq(f->manifest_length, 156);
	ck_assert_ptr_nonnull(SHA256(f->manifest, f->manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f->current),
			 0);
	put_file(f->dirfd, "CURRENT", f->current, sizeof(f->current));
	put_file(f->dirfd, selected_name, f->manifest, f->manifest_length);
	free(manifest);
}

static void fixture_unpublished(struct fixture *f)
{
	fixture_init(f, REFFS_V4_INODE_PREPARING);
	fixture_empty(f);
	ck_assert_int_eq(unlinkat(f->dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(unlinkat(f->dirfd, selected_name, 0), 0);
}

static void fixture_done(struct fixture *f)
{
	for (size_t i = 0; i < 3; i++)
		if (f->generation_names[i][0])
			(void)unlinkat(f->dirfd, f->generation_names[i], 0);
	if (f->successor_name[0])
		(void)unlinkat(f->dirfd, f->successor_name, 0);
	(void)unlinkat(f->dirfd, "temp-successor", 0);
	(void)unlinkat(f->dirfd, "inode", 0);
	(void)unlinkat(f->dirfd, "CURRENT", 0);
	(void)unlinkat(f->dirfd, "manifest-1", 0);
	(void)unlinkat(f->dirfd, selected_name, 0);
	(void)unlinkat(f->dirfd, "temp-manifest", 0);
	(void)unlinkat(f->dirfd, "temp-current", 0);
	(void)unlinkat(f->dirfd, "temp-write-current", 0);
	ck_assert_int_eq(close(f->dirfd), 0);
	ck_assert_int_eq(rmdir(f->path), 0);
}

static int read_root(struct fixture *f, struct reffs_v4_inode_record *inode,
		     struct reffs_v4_retained_manifest **manifest)
{
	return reffs_v4_retained_root_read_at(
		f->dirfd, "inode", "CURRENT", "manifest-1", f->inode.store_id,
		f->inode.super_id, f->inode.inode_no, 1, inode, manifest);
}

static int publish_initial(struct fixture *f, bool *manifest_linked,
			   bool *current_linked)
{
	return reffs_v4_retained_root_publish_initial_at(
		f->dirfd, "inode", "temp-manifest", "temp-current",
		f->inode.store_id, f->inode.super_id, f->inode.inode_no,
		f->manifest, f->manifest_length, manifest_linked,
		current_linked);
}

static size_t successor_manifest_count(struct fixture *f, uint32_t count,
				       uint8_t *out, size_t capacity)
{
	struct reffs_v4_retained_manifest *next =
		calloc(1, sizeof(*next) + count * sizeof(next->rows[0]));
	struct reffs_v4_retained_current prior;
	size_t length = 0;

	ck_assert_ptr_nonnull(next);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 f->current, sizeof(f->current), &prior),
			 0);
	memcpy(next->store_id, f->inode.store_id, 16);
	memcpy(next->super_id, f->inode.super_id, 16);
	memcpy(next->file_id, f->inode.file_id, 16);
	memcpy(next->manifest_id, prior.manifest_id, 16);
	next->manifest_id[0] ^= 0x40;
	next->inode_no = f->inode.inode_no;
	next->sequence = prior.sequence + 1;
	next->nominal_stride = 4096;
	next->checksum_algorithm = 1;
	next->high_water = count;
	next->count = count;
	for (uint32_t i = 0; i < count; i++) {
		next->rows[i].index = i;
		next->rows[i].successor_id[0] = 0x91 + i;
		next->rows[i].successor_phase = 1;
		next->rows[i].guard_generation = 0;
		next->rows[i].guard_writer = 10;
	}
	ck_assert_int_eq(reffs_v4_retained_manifest_name(next->manifest_id,
							 f->successor_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, out, capacity,
							   &length),
			 0);
	ck_assert_uint_eq(length,
			  REFFS_V4_RETAINED_MANIFEST_HEADER +
				  count * REFFS_V4_RETAINED_MANIFEST_ROW +
				  REFFS_V4_RETAINED_MANIFEST_SEAL);
	free(next);
	return length;
}

static size_t successor_manifest(struct fixture *f, uint8_t out[300])
{
	return successor_manifest_count(f, 2, out, 300);
}

static int stage_successor(struct fixture *f, const uint8_t *next,
			   size_t next_length, const uint64_t *indices,
			   uint32_t count, bool *linked,
			   uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN])
{
	return reffs_v4_retained_write_manifest_stage_at(
		f->dirfd, "inode", "temp-successor", f->inode.store_id,
		f->inode.super_id, f->inode.inode_no, f->current,
		sizeof(f->current), f->manifest, f->manifest_length, next,
		next_length, 2, indices, count, linked, planned);
}

static void publish_generation_id_owner(struct fixture *f, uint32_t index,
					uint8_t generation_id,
					uint8_t predecessor_id,
					uint32_t guard_generation,
					size_t name_slot, chunk_owner4 owner)
{
	static const uint8_t payload[] = { 0x41, 0x42, 0x43 };
	struct reffs_v4_retained_generation generation = { 0 };
	chunk_guard4 guard = { .cg_client_id = owner.co_client_id };
	uint8_t bytes[256];
	size_t length = 0;
	bool linked = false;

	ck_assert_uint_lt(name_slot, 3);
	guard.cg_gen_id = guard_generation;
	memcpy(generation.store_id, f->inode.store_id, 16);
	memcpy(generation.super_id, f->inode.super_id, 16);
	memcpy(generation.file_id, f->inode.file_id, 16);
	generation.generation_id[0] = generation_id;
	generation.predecessor_id[0] = predecessor_id;
	generation.inode_no = f->inode.inode_no;
	generation.index = index;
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
				 &generation, bytes, sizeof(bytes), &length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(
				 generation.generation_id,
				 f->generation_names[name_slot]),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f->dirfd,
				 name_slot == 2 ? "gen-temp-visible" :
						  (name_slot ? "gen-temp-1" :
							       "gen-temp-0"),
				 bytes, length, &linked),
			 0);
	ck_assert(linked);
}

static void publish_generation_id(struct fixture *f, uint32_t index,
				  uint8_t generation_id, uint8_t predecessor_id,
				  uint32_t guard_generation, size_t name_slot)
{
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = generation_id >= 0x91 ? 11 + index :
								generation_id };

	publish_generation_id_owner(f, index, generation_id, predecessor_id,
				    guard_generation, name_slot, owner);
}

static void publish_generation(struct fixture *f, uint32_t index)
{
	ck_assert_uint_lt(index, 2);
	publish_generation_id(f, index, 0x91 + index, 0, 0, index);
}

static int stage_checked_guard_indices(
	struct fixture *f, const uint8_t *next, size_t next_length,
	const uint64_t *indices, uint32_t count, bool guard_check,
	uint32_t expected_generation, uint32_t expected_writer, uint32_t writer,
	bool *linked, uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN])
{
	chunk_owner4 owners[2];

	ck_assert_uint_le(count, 2);
	for (uint32_t i = 0; i < count; i++)
		owners[i] = (chunk_owner4){ .co_cohort_id = 9,
					    .co_client_id = writer,
					    .co_id = 11 + indices[i] };
	const struct reffs_v4_retained_write_stage_inputs inputs = {
		.dirfd = f->dirfd,
		.inode_name = "inode",
		.manifest_temp_name = "temp-successor",
		.store_id = f->inode.store_id,
		.super_id = f->inode.super_id,
		.inode_no = f->inode.inode_no,
		.old_current = f->current,
		.old_current_length = sizeof(f->current),
		.old_manifest = f->manifest,
		.old_manifest_length = f->manifest_length,
		.successor_manifest = next,
		.successor_manifest_length = next_length,
		.max_rows = 2,
		.changed_indices = indices,
		.owners = owners,
		.changed_count = count,
		.guard_check = guard_check,
		.expected_guard_generation = expected_generation,
		.expected_guard_writer = expected_writer,
		.writer_client_id = writer,
	};

	return reffs_v4_retained_write_manifest_stage_checked_at(
		&inputs, linked, planned);
}

static int stage_checked_indices(struct fixture *f, const uint8_t *next,
				 size_t next_length, const uint64_t *indices,
				 uint32_t count, bool *linked,
				 uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN])
{
	return stage_checked_guard_indices(f, next, next_length, indices, count,
					   false, 0, 0, 10, linked, planned);
}

static int select_checked(struct fixture *f, const uint8_t *next,
			  size_t next_length, bool *manifest_linked,
			  bool *selection_visible,
			  uint8_t selected[REFFS_V4_RETAINED_CURRENT_LEN])
{
	static const uint64_t indices[] = { 0, 1 };
	static const chunk_owner4 owners[] = {
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 11 },
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 12 },
	};
	const struct reffs_v4_retained_write_stage_inputs inputs = {
		.dirfd = f->dirfd,
		.inode_name = "inode",
		.manifest_temp_name = "temp-successor",
		.store_id = f->inode.store_id,
		.super_id = f->inode.super_id,
		.inode_no = f->inode.inode_no,
		.old_current = f->current,
		.old_current_length = sizeof(f->current),
		.old_manifest = f->manifest,
		.old_manifest_length = f->manifest_length,
		.successor_manifest = next,
		.successor_manifest_length = next_length,
		.max_rows = 2,
		.changed_indices = indices,
		.owners = owners,
		.changed_count = 2,
		.writer_client_id = 10,
	};

	return reffs_v4_retained_write_select_checked_at(
		&inputs, "temp-write-current", manifest_linked,
		selection_visible, selected);
}

static int stage_checked(struct fixture *f, const uint8_t *next,
			 size_t next_length, bool *linked,
			 uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN])
{
	const uint64_t indices[] = { 0, 1 };

	return stage_checked_indices(f, next, next_length, indices, 2, linked,
				     planned);
}

static size_t
encode_one_pending_successor(struct fixture *f,
			     struct reffs_v4_retained_manifest *next,
			     uint8_t out[REFFS_V4_RETAINED_MANIFEST_HEADER +
					 REFFS_V4_RETAINED_MANIFEST_ROW +
					 REFFS_V4_RETAINED_MANIFEST_SEAL])
{
	size_t length = 0;

	ck_assert_int_eq(reffs_v4_retained_manifest_name(next->manifest_id,
							 f->successor_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 next, out,
				 REFFS_V4_RETAINED_MANIFEST_HEADER +
					 REFFS_V4_RETAINED_MANIFEST_ROW +
					 REFFS_V4_RETAINED_MANIFEST_SEAL,
				 &length),
			 0);
	return length;
}

static struct reffs_v4_retained_manifest *
one_pending_successor(struct fixture *f)
{
	struct reffs_v4_retained_manifest *next = NULL;

	ck_assert_int_eq(reffs_v4_retained_manifest_decode(
				 f->manifest, f->manifest_length, 1, &next),
			 0);
	ck_assert_uint_eq(next->count, 1);
	next->manifest_id[0] ^= 0x40;
	next->sequence++;
	next->rows[0].successor_id[0] = 0x91;
	next->rows[0].successor_phase = 1;
	next->rows[0].guard_generation = 6;
	next->rows[0].guard_writer = 10;
	return next;
}

START_TEST(test_preparing_and_enabled_readback)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(manifest->count, 1);
	reffs_v4_retained_manifest_free(manifest);
	manifest = NULL;
	f.inode.phase = REFFS_V4_INODE_ENABLED;
	put_inode(&f);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	reffs_v4_retained_manifest_free(manifest);
	fixture_done(&f);
}
END_TEST

START_TEST(test_empty_root_enable_and_cold_retry)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = false;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 0);
	ck_assert(renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0, &inode,
				 &manifest),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(inode.revision, 2);
	ck_assert_uint_eq(manifest->count, 0);
	reffs_v4_retained_manifest_free(manifest);
	renamed = true;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -EALREADY);
	ck_assert(!renamed);
	fixture_done(&f);
}
END_TEST

START_TEST(test_nonempty_root_refuses_enable)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = true;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1,
				 &renamed),
			 -ENOENT);
	ck_assert(!renamed);
	renamed = true;
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1,
				 &renamed),
			 -EINVAL);
	ck_assert(!renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	fixture_done(&f);
}
END_TEST

START_TEST(test_enable_file_sync_stop_retains_preparing)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = true;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -EIO);
	ck_assert(!renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), 0);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_int_eq(unlinkat(f.dirfd, "staging", 0), 0);
	fail_file_sync = false;
	fixture_done(&f);
}
END_TEST

START_TEST(test_enable_directory_sync_stop_reports_visible_record)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = false;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -EIO);
	ck_assert(renamed);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	/* Visibility after the injected cut is not a durable success claim. */
	fail_directory_sync = false;
	fixture_done(&f);
}
END_TEST

START_TEST(test_enable_refuses_stale_inode_after_temp_sync)
{
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool renamed = true;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	fixture_empty(&f);
	mutate_inode_on_sync = &f;
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 -ESTALE);
	ck_assert(!renamed);
	ck_assert_int_eq(faccessat(f.dirfd, "staging", F_OK, 0), 0);
	ck_assert_int_eq(reffs_v4_inode_read_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, &inode),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(inode.revision, 2);
	ck_assert_int_eq(unlinkat(f.dirfd, "staging", 0), 0);
	fixture_done(&f);
}
END_TEST

START_TEST(test_current_directed_selection)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	/* An unrelated valid file cannot substitute for CURRENT's target. */
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	put_file(f.dirfd, selected_name, f.manifest, sizeof(f.manifest));
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &manifest),
			 0);
	ck_assert_uint_eq(manifest->sequence, 2);
	reffs_v4_retained_manifest_free(manifest);
	manifest = (void *)0x1;
	inode = before;
	ck_assert_int_eq(unlinkat(f.dirfd, selected_name, 0), 0);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_missing_and_invalid_names_preserve_outputs)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_PREPARING);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	ck_assert_int_eq(reffs_v4_retained_root_read_at(
				 f.dirfd, "inode", "CURRENT", "../bad",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no, 1, &inode, &manifest),
			 -EINVAL);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -ENOENT);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(unlinkat(f.dirfd, "manifest-1", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -ENOENT);
	put_file(f.dirfd, "manifest-1", f.manifest, sizeof(f.manifest));
	f.inode.phase = REFFS_V4_INODE_ENABLED;
	put_inode(&f);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	ck_assert_int_eq(unlinkat(f.dirfd, "inode", 0), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -ENOENT);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_nonregular_and_damaged_files_refuse)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;
	uint8_t trailing[129];

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(symlinkat("/dev/null", f.dirfd, "CURRENT"), 0);
	ck_assert_int_ne(read_root(&f, &inode, &manifest), 0);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	ck_assert_int_eq(mkfifoat(f.dirfd, "CURRENT", 0600), 0);
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	ck_assert_int_eq(unlinkat(f.dirfd, "CURRENT", 0), 0);
	memcpy(trailing, f.current, sizeof(f.current));
	trailing[128] = 0;
	put_file(f.dirfd, "CURRENT", trailing, sizeof(trailing));
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	f.manifest[227] ^= 1;
	put_file(f.dirfd, "manifest-1", f.manifest, sizeof(f.manifest));
	ck_assert_int_eq(read_root(&f, &inode, &manifest), -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_identity_and_row_bound_refuse)
{
	struct reffs_v4_retained_manifest *manifest = (void *)0x1;
	struct reffs_v4_inode_record inode, before;
	struct fixture f;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	memset(&inode, 0xa5, sizeof(inode));
	before = inode;
	ck_assert_int_eq(reffs_v4_retained_root_read_at(
				 f.dirfd, "inode", "CURRENT", "manifest-1",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no + 1, 1, &inode, &manifest),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_retained_root_read_at(
				 f.dirfd, "inode", "CURRENT", "manifest-1",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no, 0, &inode, &manifest),
			 -EBADMSG);
	ck_assert_mem_eq(&inode, &before, sizeof(inode));
	ck_assert_ptr_eq(manifest, (void *)0x1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_publish_then_enable_offline)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool manifest_linked = false, current_linked = false, renamed = false;

	fixture_unpublished(&f);
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(manifest_linked);
	ck_assert(current_linked);
	ck_assert_int_eq(reffs_v4_inode_enable_empty_at(
				 f.dirfd, "staging", "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0,
				 &renamed),
			 0);
	ck_assert(renamed);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0, &inode,
				 &manifest),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_ENABLED);
	ck_assert_uint_eq(manifest->count, 0);
	reffs_v4_retained_manifest_free(manifest);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_publication_and_exact_retry)

{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct fixture f;
	bool manifest_linked = false, current_linked = false;

	fixture_unpublished(&f);
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(manifest_linked);
	ck_assert(current_linked);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 0, &inode,
				 &manifest),
			 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(manifest->count, 0);
	reffs_v4_retained_manifest_free(manifest);
	manifest_linked = true;
	current_linked = true;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(!current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-manifest", F_OK, 0), -1);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-current", F_OK, 0), -1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_publication_conflict_and_input_refusal)
{
	struct fixture f;
	bool manifest_linked = true, current_linked = true;

	fixture_unpublished(&f);
	f.manifest[155] ^= 1;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!current_linked);
	f.manifest[155] ^= 1;
	put_file(f.dirfd, selected_name, f.current, sizeof(f.current));
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EBADMSG);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	ck_assert(!manifest_linked);
	ck_assert(!current_linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_current_conflict_refuses_retry)
{
	struct fixture f;
	bool manifest_linked = false, current_linked = false;

	fixture_unpublished(&f);
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	f.current[127] ^= 1;
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	manifest_linked = true;
	current_linked = true;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, selected_name, F_OK, 0), 0);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_manifest_file_sync_stop_and_retry)

{
	struct fixture f;
	bool manifest_linked = true, current_linked = true;

	fixture_unpublished(&f);
	retained_file_sync_cut = 1;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EIO);
	ck_assert(!manifest_linked);
	ck_assert(!current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-manifest", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, selected_name, F_OK, 0), -1);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	retained_file_sync_cut = 0;
	ck_assert_int_eq(unlinkat(f.dirfd, "temp-manifest", 0), 0);
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(manifest_linked);
	ck_assert(current_linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_manifest_directory_sync_stop_and_retry)
{
	struct fixture f;
	bool manifest_linked = false, current_linked = true;

	fixture_unpublished(&f);
	retained_dir_sync_cut = 1;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EIO);
	ck_assert(manifest_linked);
	ck_assert(!current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, selected_name, F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	retained_dir_sync_cut = 0;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(current_linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_manifest_readback_sync_stop_and_retry)
{
	struct fixture f;
	bool manifest_linked = false, current_linked = true;

	fixture_unpublished(&f);
	retained_file_sync_cut = 2;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EIO);
	ck_assert(manifest_linked);
	ck_assert(!current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, selected_name, F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	retained_file_sync_cut = 0;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(current_linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_current_file_sync_stop_and_retry)

{
	struct fixture f;
	bool manifest_linked = false, current_linked = true;

	fixture_unpublished(&f);
	retained_file_sync_cut = 3;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EIO);
	ck_assert(manifest_linked);
	ck_assert(!current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-current", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	retained_file_sync_cut = 0;
	ck_assert_int_eq(unlinkat(f.dirfd, "temp-current", 0), 0);
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(current_linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_initial_current_directory_sync_stop_and_retry)
{
	struct fixture f;
	bool manifest_linked = false, current_linked = false;

	fixture_unpublished(&f);
	retained_dir_sync_cut = 2;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 -EIO);
	ck_assert(manifest_linked);
	ck_assert(current_linked);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), 0);
	retained_dir_sync_cut = 0;
	ck_assert_int_eq(publish_initial(&f, &manifest_linked, &current_linked),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(!current_linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_successor_stage_and_exact_retry)
{
	struct reffs_v4_retained_manifest *selected = NULL;
	struct reffs_v4_inode_record inode = { 0 };
	struct reffs_v4_retained_current planned_record;
	struct fixture f;
	const uint64_t indices[] = { 0, 1 };
	uint8_t successor[300], planned[128], before[128];
	bool linked = false;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 0);
	ck_assert(linked);
	ck_assert_mem_ne(planned, before, sizeof(planned));
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 planned, sizeof(planned), &planned_record),
			 0);
	ck_assert_uint_eq(planned_record.sequence, 3);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-successor", F_OK, 0), -1);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 2, &inode,
				 &selected),
			 0);
	ck_assert_uint_eq(selected->count, 0); /* CURRENT is still old. */
	reffs_v4_retained_manifest_free(selected);
	linked = true;
	memcpy(before, planned, sizeof(before));
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 0);
	ck_assert(!linked);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_requires_all_references)
{
	struct fixture f;
	uint8_t successor[300], planned[128], before[128];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	ck_assert_int_eq(stage_checked(&f, successor, length, &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-successor", F_OK, 0), -1);
	publish_generation(&f, 0);
	ck_assert_int_eq(stage_checked(&f, successor, length, &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	publish_generation(&f, 1);
	ck_assert_int_eq(stage_checked(&f, successor, length, &linked, planned),
			 0);
	ck_assert(linked);
	ck_assert_mem_ne(planned, before, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	memcpy(before, planned, sizeof(before));
	memset(planned, 0xa5, sizeof(planned));
	linked = true;
	ck_assert_int_eq(stage_checked(&f, successor, length, &linked, planned),
			 0);
	ck_assert(!linked);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_reports_postlink_failure)
{
	struct fixture f;
	uint8_t successor[300], planned[128], before[128];
	bool linked = false;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	retained_dir_sync_calls = 0;
	retained_dir_sync_cut = 1;
	ck_assert_int_eq(stage_checked(&f, successor, length, &linked, planned),
			 -EIO);
	ck_assert(linked);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), 0);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	retained_dir_sync_cut = 0;
	linked = true;
	ck_assert_int_eq(stage_checked(&f, successor, length, &linked, planned),
			 0);
	ck_assert(!linked);
	ck_assert_mem_ne(planned, before, sizeof(planned));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_requires_requested_owner_before_selection)
{
	struct fixture f;
	const uint64_t indices[] = { 0, 1 };
	chunk_owner4 owners[] = {
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 11 },
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 12 },
	};
	struct reffs_v4_retained_write_stage_inputs inputs;
	uint8_t successor[300], planned[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t before[sizeof(planned)];
	bool manifest_linked = true, selection_visible = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	inputs = (struct reffs_v4_retained_write_stage_inputs){
		.dirfd = f.dirfd,
		.inode_name = "inode",
		.manifest_temp_name = "temp-successor",
		.store_id = f.inode.store_id,
		.super_id = f.inode.super_id,
		.inode_no = f.inode.inode_no,
		.old_current = f.current,
		.old_current_length = sizeof(f.current),
		.old_manifest = f.manifest,
		.old_manifest_length = f.manifest_length,
		.successor_manifest = successor,
		.successor_manifest_length = length,
		.max_rows = 2,
		.changed_indices = indices,
		.changed_count = 2,
		.writer_client_id = 10,
	};
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	ck_assert_int_eq(reffs_v4_retained_write_manifest_stage_checked_at(
				 &inputs, &manifest_linked, planned),
			 -EINVAL);
	ck_assert(!manifest_linked);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	inputs.owners = owners;
	owners[1].co_client_id++;
	ck_assert_int_eq(reffs_v4_retained_write_select_checked_at(
				 &inputs, "temp-write-current",
				 &manifest_linked, &selection_visible, planned),
			 -EINVAL);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	owners[1].co_client_id--;
	owners[1].co_id++;
	ck_assert_int_eq(reffs_v4_retained_write_select_checked_at(
				 &inputs, "temp-write-current",
				 &manifest_linked, &selection_visible, planned),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	owners[1].co_id--;
	owners[1].co_cohort_id++;
	ck_assert_int_eq(reffs_v4_retained_write_select_checked_at(
				 &inputs, "temp-write-current",
				 &manifest_linked, &selection_visible, planned),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	owners[1].co_cohort_id--;
	ck_assert_int_eq(reffs_v4_retained_write_select_checked_at(
				 &inputs, "temp-write-current",
				 &manifest_linked, &selection_visible, planned),
			 0);
	ck_assert(manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_ne(planned, before, sizeof(planned));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_request_checked_selects_only_matching_successor)
{
	struct fixture f;
	uint8_t payload[] = { 0x41, 0x42, 0x43 };
	const uint64_t index = 0;
	uint32_t owner_id = 11;
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };
	uint8_t checksum_bytes[64], successor[300];
	uint8_t selected[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t before[sizeof(selected)];
	uint32_t checksum_len = 0;
	checksum4 checksum = {
		.cs_algorithm = CHECKSUM_ALG_CRC32,
		.cs_value = { .cs_value_val = (char *)checksum_bytes },
	};
	CHUNK_WRITE4args request = {
		.cwa_cohort_id = 9,
		.cwa_client_id = 10,
		.cwa_co_ids = { .cwa_co_ids_len = 1,
				.cwa_co_ids_val = &owner_id },
		.cwa_payload_id = 12,
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = 4096,
		.cwa_checksums = { .cwa_checksums_len = 1,
				   .cwa_checksums_val = &checksum },
		.cwa_chunks = { .cwa_chunks_len = sizeof(payload),
				.cwa_chunks_val = (char *)payload },
	};
	struct reffs_v4_retained_write_stage_inputs inputs;
	bool linked = true, visible = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest_count(&f, 1, successor, sizeof(successor));
	publish_generation(&f, 0);
	inputs = (struct reffs_v4_retained_write_stage_inputs){
		.dirfd = f.dirfd,
		.inode_name = "inode",
		.manifest_temp_name = "temp-successor",
		.store_id = f.inode.store_id,
		.super_id = f.inode.super_id,
		.inode_no = f.inode.inode_no,
		.old_current = f.current,
		.old_current_length = sizeof(f.current),
		.old_manifest = f.manifest,
		.old_manifest_length = f.manifest_length,
		.successor_manifest = successor,
		.successor_manifest_length = length,
		.max_rows = 2,
		.changed_indices = &index,
		.owners = &owner,
		.changed_count = 1,
		.writer_client_id = 10,
	};
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_CRC32, &request.cwa_guard, &owner,
				 request.cwa_payload_id, payload,
				 sizeof(payload), checksum_bytes,
				 &checksum_len),
			 0);
	checksum.cs_value.cs_value_len = checksum_len;
	memset(selected, 0xa5, sizeof(selected));
	memcpy(before, selected, sizeof(before));
	request.cwa_payload_id++;
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EBADMSG);
	ck_assert(!linked && !visible);
	request.cwa_payload_id--;
	checksum_bytes[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EBADMSG);
	ck_assert(!linked && !visible);
	checksum_bytes[0] ^= 1;
	inputs.guard_check = true;
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EINVAL);
	ck_assert(!linked && !visible);
	inputs.guard_check = false;
	owner_id++;
	request.cwa_checksums.cwa_checksums_len = 0;
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EBADMSG);
	ck_assert(!linked && !visible);
	owner_id--;
	payload[1] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EBADMSG);
	ck_assert(!linked && !visible);
	payload[1] ^= 1;
	request.cwa_checksums.cwa_checksums_len = 1;
	request.cwa_chunk_size = sizeof(payload);
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EINVAL);
	ck_assert(!linked && !visible);
	request.cwa_chunk_size = 4096;
	ck_assert_mem_eq(selected, before, sizeof(selected));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 0);
	ck_assert(linked && visible);
	ck_assert_mem_ne(selected, before, sizeof(selected));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_result_selects_only_accepted_position)
{
	struct reffs_v4_retained_manifest *next = NULL;
	struct reffs_v4_retained_manifest *selected_manifest = NULL;
	struct reffs_v4_inode_record selected_inode;
	struct fixture f;
	uint8_t payload[4099] = { 0 };
	uint8_t checksum_bytes[2][64], successor[300];
	uint8_t selected[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t before[sizeof(selected)];
	const uint8_t verifier[NFS4_VERIFIER_SIZE] = { 1, 2, 3, 4 };
	uint32_t ids[] = { 11, 12 };
	uint32_t checksum_len;
	const uint64_t index = 1;
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 12 };
	checksum4 checksums[2] = { 0 };
	struct reffs_v4_write_result_entry entries[2] = {
		{ .status = NFS4ERR_IO,
		  .owner = { .co_cohort_id = 9,
			     .co_client_id = 10,
			     .co_id = 11 } },
		{ .status = NFS4_OK,
		  .owner = { .co_cohort_id = 9,
			     .co_client_id = 10,
			     .co_id = 12 } },
	};
	CHUNK_WRITE4args request = {
		.cwa_cohort_id = 9,
		.cwa_client_id = 10,
		.cwa_co_ids = { .cwa_co_ids_len = 2, .cwa_co_ids_val = ids },
		.cwa_payload_id = 12,
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = 4096,
		.cwa_checksums = { .cwa_checksums_len = 2,
				   .cwa_checksums_val = checksums },
		.cwa_chunks = { .cwa_chunks_len = sizeof(payload),
				.cwa_chunks_val = (char *)payload },
	};
	struct reffs_v4_retained_write_stage_inputs inputs;
	CHUNK_WRITE4res result, untouched;
	bool linked = true, visible = true;
	size_t length;

	memcpy(payload + 4096, "ABC", 3);
	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest_count(&f, 1, successor, sizeof(successor));
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(successor, length, 2,
							   &next),
			 0);
	next->high_water = 2;
	next->rows[0].index = 1;
	next->rows[0].successor_id[0] = 0x92;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 next, successor, sizeof(successor), &length),
			 0);
	reffs_v4_retained_manifest_free(next);
	publish_generation(&f, 1);
	inputs = (struct reffs_v4_retained_write_stage_inputs){
		.dirfd = f.dirfd,
		.inode_name = "inode",
		.manifest_temp_name = "temp-successor",
		.store_id = f.inode.store_id,
		.super_id = f.inode.super_id,
		.inode_no = f.inode.inode_no,
		.old_current = f.current,
		.old_current_length = sizeof(f.current),
		.old_manifest = f.manifest,
		.old_manifest_length = f.manifest_length,
		.successor_manifest = successor,
		.successor_manifest_length = length,
		.max_rows = 2,
		.changed_indices = &index,
		.owners = &owner,
		.changed_count = 1,
		.writer_client_id = 10,
	};
	for (uint32_t i = 0; i < 2; i++) {
		chunk_owner4 request_owner = {
			.co_cohort_id = 9,
			.co_client_id = 10,
			.co_id = ids[i],
		};
		uint32_t len = i ? 3 : 4096;

		ck_assert_int_eq(chunk_checksum_request_digest(
					 CHECKSUM_ALG_CRC32, &request.cwa_guard,
					 &request_owner, request.cwa_payload_id,
					 payload + i * 4096, len,
					 checksum_bytes[i], &checksum_len),
				 0);
		checksums[i].cs_algorithm = CHECKSUM_ALG_CRC32;
		checksums[i].cs_value.cs_value_len = checksum_len;
		checksums[i].cs_value.cs_value_val = (char *)checksum_bytes[i];
	}
	memset(selected, 0xa5, sizeof(selected));
	memcpy(before, selected, sizeof(before));
	memset(&result, 0xa5, sizeof(result));
	untouched = result;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 79, "temp-write-current", &linked,
				 &visible, selected, &result),
			 -EMSGSIZE);
	ck_assert(!linked && !visible);
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	entries[0].status = NFS4_OK;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-write-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	ck_assert(!linked && !visible);
	entries[0].status = NFS4ERR_IO;
	entries[1].owner.co_id++;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-write-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	ck_assert(!linked && !visible);
	entries[1].owner.co_id--;
	checksum_bytes[0][0] ^= 1;
	entries[0].status = NFS4ERR_DELAY;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-write-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	ck_assert(!linked && !visible);
	entries[0].status = NFS4ERR_IO;
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_mem_eq(selected, before, sizeof(selected));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ids[0] = ids[1];
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EINVAL);
	ck_assert(!linked && !visible);
	ids[0] = 11;
	checksums[0].cs_algorithm = CHECKSUM_ALG_SHA256;
	ck_assert_int_eq(reffs_v4_retained_write_select_request_checked_at(
				 &inputs, &request, "temp-write-current",
				 &linked, &visible, selected),
			 -EINVAL);
	ck_assert(!linked && !visible);
	checksums[0].cs_algorithm = CHECKSUM_ALG_CRC32;
	ck_assert_mem_eq(selected, before, sizeof(selected));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	retained_dir_sync_calls = 0;
	retained_dir_sync_cut = 2;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-write-current", &linked,
				 &visible, selected, &result),
			 -EIO);
	ck_assert(linked && visible);
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_mem_eq(selected, before, sizeof(selected));
	retained_dir_sync_cut = 0;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-write-current", &linked,
				 &visible, selected, &result),
			 0);
	ck_assert(!linked && visible);
	ck_assert_mem_ne(selected, before, sizeof(selected));
	ck_assert_int_eq(result.cwr_status, NFS4_OK);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_count, 1);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				  .cwr_block_status_len,
			  2);
	ck_assert_int_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				 .cwr_block_status_val[0],
			 NFS4ERR_IO);
	ck_assert_int_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				 .cwr_block_status_val[1],
			 NFS4_OK);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners
				  .cwr_owners_val[1]
				  .co_id,
			  12);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners
				  .cwr_owners_val[0]
				  .co_id,
			  11);
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 2,
				 &selected_inode, &selected_manifest),
			 0);
	ck_assert_uint_eq(selected_manifest->high_water, 2);
	ck_assert_uint_eq(selected_manifest->count, 1);
	ck_assert_uint_eq(selected_manifest->rows[0].index, 1);
	ck_assert_uint_eq(selected_manifest->rows[0].successor_id[0], 0x92);
	reffs_v4_retained_manifest_free(selected_manifest);
	reffs_v4_checksum_plan_write_wire_free(&result);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_result_all_rejected_keeps_selected_root)
{
	struct fixture f;
	uint8_t payload[4099] = { 0 };
	uint8_t checksum_bytes[2][64];
	uint8_t selected[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t current_before[sizeof(f.current)];
	uint8_t malformed_manifest[sizeof(f.manifest)];
	const uint8_t verifier[NFS4_VERIFIER_SIZE] = { 1, 2, 3, 4 };
	uint32_t ids[] = { 11, 12 };
	uint32_t checksum_len;
	checksum4 checksums[2] = { 0 };
	struct reffs_v4_write_result_entry entries[2] = {
		{ .status = NFS4ERR_IO,
		  .owner = { .co_cohort_id = 9,
			     .co_client_id = 10,
			     .co_id = 11 } },
		{ .status = NFS4ERR_NOSPC,
		  .owner = { .co_cohort_id = 9,
			     .co_client_id = 10,
			     .co_id = 12 } },
	};
	CHUNK_WRITE4args request = {
		.cwa_cohort_id = 9,
		.cwa_client_id = 10,
		.cwa_co_ids = { .cwa_co_ids_len = 2, .cwa_co_ids_val = ids },
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = 4096,
		.cwa_chunks = { .cwa_chunks_len = sizeof(payload),
				.cwa_chunks_val = (char *)payload },
	};
	struct reffs_v4_retained_write_stage_inputs inputs;
	CHUNK_WRITE4res result, untouched;
	bool linked = true, visible = true;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	inputs = (struct reffs_v4_retained_write_stage_inputs){
		.dirfd = f.dirfd,
		.inode_name = "inode",
		.store_id = f.inode.store_id,
		.super_id = f.inode.super_id,
		.inode_no = f.inode.inode_no,
		.old_current = f.current,
		.old_current_length = sizeof(f.current),
		.old_manifest = f.manifest,
		.old_manifest_length = f.manifest_length,
		.max_rows = 2,
		.writer_client_id = 10,
	};
	memset(selected, 0xa5, sizeof(selected));
	memset(&result, 0xa5, sizeof(result));
	untouched = result;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 79, "temp-current", &linked,
				 &visible, selected, &result),
			 -EMSGSIZE);
	ck_assert(!linked && !visible);
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	request.cwa_co_ids.cwa_co_ids_len = 1;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	request.cwa_co_ids.cwa_co_ids_len = 2;
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	/* The selected manifest names a generation that is not present. */
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-current", &linked,
				 &visible, selected, &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	fixture_empty(&f);
	inputs.old_manifest_length = f.manifest_length;
	memcpy(malformed_manifest, f.manifest, f.manifest_length);
	malformed_manifest[0] ^= 1;
	inputs.old_manifest = malformed_manifest;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-current", &linked,
				 &visible, selected, &result),
			 -EBADMSG);
	inputs.old_manifest = f.manifest;
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	for (uint32_t i = 0; i < 2; i++) {
		chunk_owner4 owner = {
			.co_cohort_id = request.cwa_cohort_id,
			.co_client_id = request.cwa_client_id,
			.co_id = ids[i],
		};
		uint32_t length = i ? 3 : 4096;

		ck_assert_int_eq(chunk_checksum_request_digest(
					 CHECKSUM_ALG_CRC32, &request.cwa_guard,
					 &owner, request.cwa_payload_id,
					 payload + i * 4096, length,
					 checksum_bytes[i], &checksum_len),
				 0);
		checksums[i].cs_algorithm = CHECKSUM_ALG_CRC32;
		checksums[i].cs_value.cs_value_len = checksum_len;
		checksums[i].cs_value.cs_value_val = (char *)checksum_bytes[i];
	}
	request.cwa_checksums.cwa_checksums_len = 2;
	request.cwa_checksums.cwa_checksums_val = checksums;
	checksum_bytes[0][0] ^= 1;
	entries[0].status = NFS4ERR_NOSPC;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	ck_assert(!linked && !visible);
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	entries[0].status = NFS4ERR_IO;
	memcpy(current_before, f.current, sizeof(current_before));
	f.current[0] ^= 1;
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-current", &linked,
				 &visible, selected, &result),
			 -EBADMSG);
	memcpy(f.current, current_before, sizeof(f.current));
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, entries, 2, FILE_SYNC4,
				 verifier, 80, "temp-current", &linked,
				 &visible, selected, &result),
			 0);
	ck_assert(!linked && !visible);
	ck_assert_mem_eq(selected, f.current, sizeof(selected));
	ck_assert_int_eq(result.cwr_status, NFS4_OK);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_count, 0);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				  .cwr_block_status_len,
			  2);
	ck_assert_int_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				 .cwr_block_status_val[0],
			 NFS4ERR_IO);
	ck_assert_int_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				 .cwr_block_status_val[1],
			 NFS4ERR_NOSPC);
	ck_assert_int_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_activated
				 .cwr_block_activated_val[0],
			 FALSE);
	ck_assert_int_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_activated
				 .cwr_block_activated_val[1],
			 FALSE);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners
				  .cwr_owners_val[0]
				  .co_id,
			  ids[0]);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners
				  .cwr_owners_val[1]
				  .co_id,
			  ids[1]);
	reffs_v4_checksum_plan_write_wire_free(&result);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	assert_file_exact(f.dirfd, selected_name, f.manifest,
			  f.manifest_length);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-current", F_OK, 0), -1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_result_zero_payload_keeps_selected_root)
{
	struct fixture f;
	uint8_t selected[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t corrupted[sizeof(f.current)];
	const uint8_t verifier[NFS4_VERIFIER_SIZE] = { 7, 8 };
	CHUNK_WRITE4args request = {
		.cwa_offset = UINT64_MAX,
		.cwa_client_id = 10,
		.cwa_chunk_size = 4096,
		.cwa_guard = { .cwg_check = FALSE },
	};
	struct reffs_v4_retained_write_stage_inputs inputs;
	CHUNK_WRITE4res result, untouched;
	bool linked = true, visible = true;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	inputs = (struct reffs_v4_retained_write_stage_inputs){
		.dirfd = f.dirfd,
		.inode_name = "inode",
		.store_id = f.inode.store_id,
		.super_id = f.inode.super_id,
		.inode_no = f.inode.inode_no,
		.old_current = f.current,
		.old_current_length = sizeof(f.current),
		.old_manifest = f.manifest,
		.old_manifest_length = f.manifest_length,
		.max_rows = 2,
		.writer_client_id = 10,
	};
	memset(selected, 0xa5, sizeof(selected));
	memset(&result, 0xa5, sizeof(result));
	untouched = result;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, NULL, 0, FILE_SYNC4,
				 verifier, 31, "temp-current", &linked,
				 &visible, selected, &result),
			 -EMSGSIZE);
	ck_assert(!linked && !visible);
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	request.cwa_co_ids.cwa_co_ids_len = 1;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, NULL, 0, FILE_SYNC4,
				 verifier, 32, "temp-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	request.cwa_co_ids.cwa_co_ids_len = 0;
	request.cwa_checksums.cwa_checksums_len = 1;
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, NULL, 0, FILE_SYNC4,
				 verifier, 32, "temp-current", &linked,
				 &visible, selected, &result),
			 -EINVAL);
	request.cwa_checksums.cwa_checksums_len = 0;
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	memcpy(corrupted, f.current, sizeof(corrupted));
	corrupted[0] ^= 1;
	put_file(f.dirfd, "CURRENT", corrupted, sizeof(corrupted));
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, NULL, 0, FILE_SYNC4,
				 verifier, 32, "temp-current", &linked,
				 &visible, selected, &result),
			 -EBADMSG);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_mem_eq(&result, &untouched, sizeof(result));
	ck_assert_int_eq(selected[0], 0xa5);
	ck_assert_int_eq(reffs_v4_retained_write_select_result_at(
				 &inputs, &request, NULL, 0, FILE_SYNC4,
				 verifier, 32, "temp-current", &linked,
				 &visible, selected, &result),
			 0);
	ck_assert(!linked && !visible);
	ck_assert_mem_eq(selected, f.current, sizeof(selected));
	ck_assert_int_eq(result.cwr_status, NFS4_OK);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_count, 0);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				  .cwr_block_status_len,
			  0);
	ck_assert_uint_eq(result.CHUNK_WRITE4res_u.cwr_resok4
				  .cwr_block_activated.cwr_block_activated_len,
			  0);
	ck_assert_uint_eq(
		result.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners.cwr_owners_len,
		0);
	reffs_v4_checksum_plan_write_wire_free(&result);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	assert_file_exact(f.dirfd, selected_name, f.manifest,
			  f.manifest_length);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-current", F_OK, 0), -1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_select_and_exact_retry)
{
	struct reffs_v4_retained_manifest *selected = NULL, *alternate = NULL;
	struct reffs_v4_inode_record inode;
	struct fixture f;
	uint8_t original;
	uint8_t successor[300], altered[300];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t before[sizeof(planned)];
	bool manifest_linked = true, selection_visible = true;
	size_t length, altered_length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, planned),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	publish_generation(&f, 1);
	int fd = openat(f.dirfd, f.generation_names[1],
			O_RDWR | O_CLOEXEC | O_NOFOLLOW);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &original, 1, 0), 1);
	uint8_t damaged = original ^ 1;

	ck_assert_int_eq(pwrite(fd, &damaged, 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, planned),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	fd = openat(f.dirfd, f.generation_names[1],
		    O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &original, 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, planned),
			 0);
	ck_assert(manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_ne(planned, f.current, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", planned, sizeof(planned));
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 2, &inode,
				 &selected),
			 0);
	ck_assert_uint_eq(selected->count, 2);
	ck_assert_uint_eq(selected->rows[0].guard_generation, 0);
	ck_assert_uint_eq(selected->rows[1].guard_generation, 0);
	reffs_v4_retained_manifest_free(selected);
	memcpy(before, planned, sizeof(before));
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, planned),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(faccessat(f.dirfd, "temp-write-current", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(successor, length, 2,
							   &alternate),
			 0);
	alternate->manifest_id[1] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(alternate, altered,
							   sizeof(altered),
							   &altered_length),
			 0);
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(select_checked(&f, altered, altered_length,
					&manifest_linked, &selection_visible,
					planned),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	for (size_t i = 0; i < sizeof(planned); i++)
		ck_assert_uint_eq(planned[i], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", before, sizeof(before));
	reffs_v4_retained_manifest_free(alternate);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_current_select_post_replace_sync_stop)
{
	struct fixture f;
	uint8_t successor[300], planned[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t selected[sizeof(planned)];
	bool manifest_linked = false, selection_visible = false;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	ck_assert_int_eq(stage_checked(&f, successor, length, &manifest_linked,
				       planned),
			 0);
	ck_assert(manifest_linked);
	memset(selected, 0xa5, sizeof(selected));
	retained_dir_sync_calls = 0;
	retained_dir_sync_cut = 1;
	ck_assert_int_eq(reffs_v4_retained_write_current_replace_at(
				 f.dirfd, "temp-write-current", f.current,
				 planned, successor, length,
				 &selection_visible),
			 -EIO);
	ck_assert(selection_visible);
	assert_file_exact(f.dirfd, "CURRENT", planned, sizeof(planned));
	retained_dir_sync_cut = 0;
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, selected),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_eq(selected, planned, sizeof(planned));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_select_post_replace_sync_stop)
{
	struct fixture f;
	const uint64_t indices[] = { 0, 1 };
	uint8_t successor[300], planned[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t selected[sizeof(planned)];
	bool manifest_linked = false, selection_visible = false;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &f.inode, f.current, sizeof(f.current),
				 f.manifest, f.manifest_length, successor,
				 length, 2, indices, 2, planned),
			 0);
	memset(selected, 0xa5, sizeof(selected));
	retained_dir_sync_calls = 0;
	retained_dir_sync_cut = 2;
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, selected),
			 -EIO);
	ck_assert(manifest_linked);
	ck_assert(selection_visible);
	for (size_t i = 0; i < sizeof(selected); i++)
		ck_assert_uint_eq(selected[i], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", planned, sizeof(planned));
	retained_dir_sync_cut = 0;
	ck_assert_int_eq(select_checked(&f, successor, length, &manifest_linked,
					&selection_visible, selected),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_eq(selected, planned, sizeof(planned));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_current_select_pre_replace_sync_stop)
{
	struct fixture f;
	uint8_t successor[300], planned[REFFS_V4_RETAINED_CURRENT_LEN];
	bool manifest_linked = false, selection_visible = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	ck_assert_int_eq(stage_checked(&f, successor, length, &manifest_linked,
				       planned),
			 0);
	ck_assert(manifest_linked);
	retained_file_sync_calls = 0;
	retained_file_sync_cut = 2;
	ck_assert_int_eq(reffs_v4_retained_write_current_replace_at(
				 f.dirfd, "temp-write-current", f.current,
				 planned, successor, length,
				 &selection_visible),
			 -EIO);
	ck_assert(!selection_visible);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(faccessat(f.dirfd, "temp-write-current", F_OK, 0), 0);
	retained_file_sync_cut = 0;
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_first_guard_and_cas)
{
	struct reffs_v4_retained_manifest *next = NULL;
	struct fixture f;
	const uint64_t indices[] = { 0, 1 };
	uint8_t successor[300], altered[300];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	bool linked = true;
	size_t length, altered_length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     indices, 2, true, 1, 0, 10,
						     &linked, planned),
			 -EAGAIN);
	ck_assert(!linked);
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     indices, 2, false, 1, 0,
						     10, &linked, planned),
			 -EINVAL);
	ck_assert(!linked);
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     indices, 2, true, 0, 0, 0,
						     &linked, planned),
			 -EINVAL);
	ck_assert(!linked);
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     indices, 2, true, 0, 0, 11,
						     &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(successor, length, 2,
							   &next),
			 0);
	next->rows[1].guard_generation = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, altered,
							   sizeof(altered),
							   &altered_length),
			 0);
	ck_assert_int_eq(stage_checked_guard_indices(
				 &f, altered, altered_length, indices, 2, true,
				 0, 0, 10, &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	for (size_t i = 0; i < sizeof(planned); i++)
		ck_assert_uint_eq(planned[i], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     indices, 2, true, 0, 0, 10,
						     &linked, planned),
			 0);
	ck_assert(linked);
	ck_assert_mem_ne(planned, f.current, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	reffs_v4_retained_manifest_free(next);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_committed_to_pending_only)
{
	struct reffs_v4_retained_manifest *next;
	struct fixture f;
	const uint64_t index[] = { 0 };
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN], before[sizeof(planned)];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	publish_generation_id(&f, 0, 1, 0, 5, 2);
	publish_generation_id(&f, 0, 0x91, 1, 6, 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &f.inode, f.current,
				 sizeof(f.current), f.manifest,
				 f.manifest_length, 1),
			 0);
	next = one_pending_successor(&f);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	next->rows[0].successor_phase = 2;
	length = encode_one_pending_successor(&f, next, successor);
	ck_assert_int_eq(stage_checked_indices(&f, successor, length, index, 1,
					       &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	next->rows[0].successor_phase = 1;
	next->rows[0].visible_phase = 0;
	memset(next->rows[0].visible_id, 0, 16);
	length = encode_one_pending_successor(&f, next, successor);
	ck_assert_int_eq(stage_checked_indices(&f, successor, length, index, 1,
					       &linked, planned),
			 -EBADMSG);
	next->rows[0].visible_phase = 3;
	next->rows[0].visible_id[0] = 1;
	next->rows[0].predecessor_id[0] = 0x33;
	length = encode_one_pending_successor(&f, next, successor);
	ck_assert_int_eq(stage_checked_indices(&f, successor, length, index, 1,
					       &linked, planned),
			 -EBADMSG);
	next->rows[0].predecessor_id[0] = 0;
	next->rows[0].guard_never_written = 1;
	length = encode_one_pending_successor(&f, next, successor);
	ck_assert_int_eq(stage_checked_indices(&f, successor, length, index, 1,
					       &linked, planned),
			 -EBADMSG);
	next->rows[0].guard_never_written = 0;
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	length = encode_one_pending_successor(&f, next, successor);
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     index, 1, true, 5, 11, 10,
						     &linked, planned),
			 -EAGAIN);
	ck_assert(!linked);
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     index, 1, true, 4, 10, 10,
						     &linked, planned),
			 -EAGAIN);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     index, 1, true, 5, 10, 10,
						     &linked, planned),
			 0);
	ck_assert(linked);
	ck_assert_mem_ne(planned, before, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	reffs_v4_retained_manifest_free(next);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_never_written_row)
{
	struct reffs_v4_retained_manifest *old = NULL, *next;
	struct reffs_v4_retained_current current;
	struct fixture f;
	const uint64_t index[] = { 0 };
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(
				 f.manifest, f.manifest_length, 1, &old),
			 0);
	memset(old->rows[0].visible_id, 0, 16);
	old->rows[0].visible_phase = 0;
	old->rows[0].guard_generation = 0;
	old->rows[0].guard_writer = 0;
	old->rows[0].guard_never_written = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(old, f.manifest,
							   sizeof(f.manifest),
							   &f.manifest_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 f.current, sizeof(f.current), &current),
			 0);
	ck_assert_ptr_nonnull(
		SHA256(f.manifest, f.manifest_length, current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f.current),
			 0);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	publish_generation_id(&f, 0, 0x91, 0, 0, 0);
	next = one_pending_successor(&f);
	next->rows[0].guard_generation = 0;
	next->rows[0].guard_never_written = 0;
	length = encode_one_pending_successor(&f, next, successor);
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     index, 1, true, 1, 0, 10,
						     &linked, planned),
			 -EAGAIN);
	ck_assert(!linked);
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     index, 1, true, 0, 0, 10,
						     &linked, planned),
			 0);
	ck_assert(linked);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(old);
	fixture_done(&f);
}
END_TEST

START_TEST(test_lifecycle_candidate_owner_and_predecessor)
{
	struct reffs_v4_retained_manifest *next;
	struct reffs_v4_retained_lifecycle_check_inputs inputs = { 0 };
	struct fixture f;
	const uint64_t index[] = { 0 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };
	uint8_t pending[REFFS_V4_RETAINED_MANIFEST_HEADER +
			REFFS_V4_RETAINED_MANIFEST_ROW +
			REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t finalized[sizeof(pending)], committed[sizeof(pending)];
	uint8_t pending_current[128], finalized_current[128], planned[128];
	size_t pending_len, finalized_len, committed_len;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	publish_generation_id(&f, 0, 1, 0, 5, 2);
	next = one_pending_successor(&f);
	pending_len = encode_one_pending_successor(&f, next, pending);
	ck_assert_int_eq(reffs_v4_retained_successor_current_plan(
				 &f.inode, f.current, sizeof(f.current),
				 f.manifest, f.manifest_length, pending,
				 pending_len, 1, pending_current),
			 0);
	next->sequence++;
	next->manifest_id[0] ^= 0x20;
	next->rows[0].successor_phase = 2;
	finalized_len = encode_one_pending_successor(&f, next, finalized);
	inputs = (struct reffs_v4_retained_lifecycle_check_inputs){
		.dirfd = f.dirfd,
		.inode = &f.inode,
		.old_current = pending_current,
		.old_current_length = sizeof(pending_current),
		.old_manifest = pending,
		.old_manifest_length = pending_len,
		.next_manifest = finalized,
		.next_manifest_length = finalized_len,
		.max_rows = 1,
		.step = REFFS_V4_RETAINED_FINALIZE,
		.changed_indices = index,
		.owners = &owner,
		.changed_count = 1,
	};
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EBADMSG); /* Missing successor. */
	publish_generation_id(&f, 0, 0x91, 0, 6, 0);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EBADMSG); /* Wrong predecessor. */
	ck_assert_int_eq(unlinkat(f.dirfd, f.generation_names[0], 0), 0);
	publish_generation_id(&f, 0, 0x91, 1, 6, 0);
	owner.co_cohort_id++;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EBADMSG);
	owner.co_cohort_id--;
	owner.co_client_id++;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EBADMSG);
	owner.co_client_id--;
	owner.co_id++;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EBADMSG);
	owner.co_id--;
	int fd = openat(f.dirfd, f.generation_names[0],
			O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	uint8_t original, damaged;

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pread(fd, &original, 1, 0), 1);
	damaged = original ^ 1;
	ck_assert_int_eq(pwrite(fd, &damaged, 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EBADMSG);
	fd = openat(f.dirfd, f.generation_names[0],
		    O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &original, 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	for (size_t i = 0; i < sizeof(planned); i++)
		ck_assert_uint_eq(planned[i], 0xa5);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 0);
	memcpy(finalized_current, planned, sizeof(planned));
	memcpy(next->rows[0].predecessor_id, next->rows[0].visible_id, 16);
	memcpy(next->rows[0].visible_id, next->rows[0].successor_id, 16);
	memset(next->rows[0].successor_id, 0, 16);
	next->rows[0].visible_phase = 3;
	next->rows[0].successor_phase = 0;
	next->sequence++;
	next->manifest_id[0] ^= 0x10;
	committed_len = encode_one_pending_successor(&f, next, committed);
	inputs.old_current = finalized_current;
	inputs.old_manifest = finalized;
	inputs.old_manifest_length = finalized_len;
	inputs.next_manifest = committed;
	inputs.next_manifest_length = committed_len;
	inputs.step = REFFS_V4_RETAINED_COMMIT;
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 0);
	ck_assert_mem_ne(planned, finalized_current, sizeof(planned));
	reffs_v4_retained_manifest_free(next);
	fixture_done(&f);
}
END_TEST

START_TEST(test_candidate_references_reject_duplicate_owner_within_row)
{
	struct reffs_v4_retained_manifest *next;
	struct fixture f;
	const uint64_t index[] = { 0 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 1 };
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t current[REFFS_V4_RETAINED_CURRENT_LEN];
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	publish_generation_id(&f, 0, 1, 0, 5, 2);
	publish_generation_id_owner(&f, 0, 0x91, 1, 6, 0, owner);
	next = one_pending_successor(&f);
	length = encode_one_pending_successor(&f, next, successor);
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &f.inode, f.current, sizeof(f.current),
				 f.manifest, f.manifest_length, successor,
				 length, 1, index, 1, current),
			 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &f.inode, current, sizeof(current),
				 successor, length, 1),
			 -EBADMSG);
	reffs_v4_retained_manifest_free(next);
	fixture_done(&f);
}
END_TEST

START_TEST(test_candidate_references_owner_unique_across_rows)
{
	const chunk_owner4 owners[] = {
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 11 },
		{ .co_cohort_id = 10, .co_client_id = 10, .co_id = 11 },
		{ .co_cohort_id = 9, .co_client_id = 11, .co_id = 11 },
	};
	const uint64_t indices[] = { 0, 1 };

	for (size_t case_no = 0; case_no < 3; case_no++) {
		struct reffs_v4_retained_manifest *next = NULL;
		struct fixture f;
		uint8_t successor[300], current[REFFS_V4_RETAINED_CURRENT_LEN];
		size_t length = 0;

		fixture_init(&f, REFFS_V4_INODE_ENABLED);
		fixture_empty(&f);
		length = successor_manifest(&f, successor);
		ck_assert_int_eq(reffs_v4_retained_manifest_decode(
					 successor, length, 2, &next),
				 0);
		next->rows[1].guard_writer = owners[case_no].co_client_id;
		ck_assert_int_eq(reffs_v4_retained_manifest_encode(
					 next, successor, sizeof(successor),
					 &length),
				 0);
		publish_generation(&f, 0);
		publish_generation_id_owner(&f, 1, 0x92, 0, 0, 1,
					    owners[case_no]);
		ck_assert_int_eq(reffs_v4_retained_write_current_plan(
					 &f.inode, f.current, sizeof(f.current),
					 f.manifest, f.manifest_length,
					 successor, length, 2, indices, 2,
					 current),
				 0);
		ck_assert_int_eq(
			reffs_v4_retained_candidate_references_check_at(
				f.dirfd, &f.inode, current, sizeof(current),
				successor, length, 2),
			case_no ? 0 : -EBADMSG);
		reffs_v4_retained_manifest_free(next);
		fixture_done(&f);
	}
}
END_TEST

START_TEST(test_lifecycle_candidate_rejects_duplicate_owner)
{
	struct reffs_v4_retained_manifest *next = NULL;
	struct reffs_v4_retained_lifecycle_check_inputs inputs = { 0 };
	struct fixture f;
	const uint64_t indices[] = { 0, 1 };
	chunk_owner4 owners[] = {
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 11 },
		{ .co_cohort_id = 9, .co_client_id = 10, .co_id = 11 },
	};
	uint8_t pending[300], finalized[300], current[128], planned[128];
	size_t pending_len, finalized_len = 0;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	pending_len = successor_manifest(&f, pending);
	publish_generation(&f, 0);
	publish_generation(&f, 1);
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &f.inode, f.current, sizeof(f.current),
				 f.manifest, f.manifest_length, pending,
				 pending_len, 2, indices, 2, current),
			 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(pending, pending_len,
							   2, &next),
			 0);
	next->sequence++;
	next->manifest_id[0] ^= 0x20;
	next->rows[0].successor_phase = 2;
	next->rows[1].successor_phase = 2;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, finalized,
							   sizeof(finalized),
							   &finalized_len),
			 0);
	inputs = (struct reffs_v4_retained_lifecycle_check_inputs){
		.dirfd = f.dirfd,
		.inode = &f.inode,
		.old_current = current,
		.old_current_length = sizeof(current),
		.old_manifest = pending,
		.old_manifest_length = pending_len,
		.next_manifest = finalized,
		.next_manifest_length = finalized_len,
		.max_rows = 2,
		.step = REFFS_V4_RETAINED_FINALIZE,
		.changed_indices = indices,
		.owners = owners,
		.changed_count = 2,
	};
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 -EINVAL);
	owners[1].co_id = 12;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_candidate_check_at(
				 &inputs, planned),
			 0);
	reffs_v4_retained_manifest_free(next);
	fixture_done(&f);
}
END_TEST

START_TEST(test_lifecycle_select_finalize_commit_and_retry)
{
	struct reffs_v4_retained_manifest *next, *selected = NULL;
	struct reffs_v4_retained_lifecycle_check_inputs inputs = { 0 };
	struct reffs_v4_inode_record inode;
	struct fixture f;
	const uint64_t index[] = { 0 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };
	char pending_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	char finalized_name[REFFS_V4_RETAINED_MANIFEST_NAME_LEN];
	uint8_t pending[REFFS_V4_RETAINED_MANIFEST_HEADER +
			REFFS_V4_RETAINED_MANIFEST_ROW +
			REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t finalized[sizeof(pending)], committed[sizeof(pending)];
	uint8_t pending_current[128], finalized_current[128],
		selected_current[128];
	uint8_t committed_expected[128];
	bool manifest_linked = false, selection_visible = false;
	size_t pending_len, finalized_len, committed_len;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	publish_generation_id(&f, 0, 1, 0, 5, 2);
	publish_generation_id(&f, 0, 0x91, 1, 6, 0);
	next = one_pending_successor(&f);
	pending_len = encode_one_pending_successor(&f, next, pending);
	memcpy(pending_name, f.successor_name, sizeof(pending_name));
	ck_assert_int_eq(stage_checked_indices(&f, pending, pending_len, index,
					       1, &manifest_linked,
					       pending_current),
			 0);
	ck_assert(manifest_linked);
	ck_assert_int_eq(reffs_v4_retained_write_current_replace_at(
				 f.dirfd, "temp-write-current", f.current,
				 pending_current, pending, pending_len,
				 &selection_visible),
			 0);
	ck_assert(selection_visible);
	next->sequence++;
	next->manifest_id[0] ^= 0x20;
	next->rows[0].successor_phase = 2;
	finalized_len = encode_one_pending_successor(&f, next, finalized);
	memcpy(finalized_name, f.successor_name, sizeof(finalized_name));
	inputs = (struct reffs_v4_retained_lifecycle_check_inputs){
		.dirfd = f.dirfd,
		.inode = &f.inode,
		.old_current = pending_current,
		.old_current_length = sizeof(pending_current),
		.old_manifest = pending,
		.old_manifest_length = pending_len,
		.next_manifest = finalized,
		.next_manifest_length = finalized_len,
		.max_rows = 1,
		.step = REFFS_V4_RETAINED_FINALIZE,
		.changed_indices = index,
		.owners = &owner,
		.changed_count = 1,
	};
	memset(selected_current, 0xa5, sizeof(selected_current));
	inputs.old_current = f.current;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_select_checked_at(
				 &inputs, "inode", "temp-successor",
				 "temp-write-current", &manifest_linked,
				 &selection_visible, selected_current),
			 -EBADMSG);
	ck_assert(!manifest_linked);
	ck_assert(!selection_visible);
	inputs.old_current = pending_current;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_select_checked_at(
				 &inputs, "inode", "temp-successor",
				 "temp-write-current", &manifest_linked,
				 &selection_visible, selected_current),
			 0);
	ck_assert(manifest_linked);
	ck_assert(selection_visible);
	memcpy(finalized_current, selected_current, sizeof(finalized_current));
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &selected),
			 0);
	ck_assert_uint_eq(selected->rows[0].successor_phase, 2);
	ck_assert_uint_eq(selected->rows[0].visible_id[0], 1);
	reffs_v4_retained_manifest_free(selected);
	selected = NULL;
	memset(selected_current, 0xa5, sizeof(selected_current));
	ck_assert_int_eq(reffs_v4_retained_lifecycle_select_checked_at(
				 &inputs, "inode", "temp-successor",
				 "temp-write-current", &manifest_linked,
				 &selection_visible, selected_current),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_eq(selected_current, finalized_current,
			 sizeof(selected_current));
	memcpy(next->rows[0].predecessor_id, next->rows[0].visible_id, 16);
	memcpy(next->rows[0].visible_id, next->rows[0].successor_id, 16);
	memset(next->rows[0].successor_id, 0, 16);
	next->rows[0].visible_phase = 3;
	next->rows[0].successor_phase = 0;
	next->sequence++;
	next->manifest_id[0] ^= 0x10;
	committed_len = encode_one_pending_successor(&f, next, committed);
	inputs.old_current = finalized_current;
	inputs.old_manifest = finalized;
	inputs.old_manifest_length = finalized_len;
	inputs.next_manifest = committed;
	inputs.next_manifest_length = committed_len;
	inputs.step = REFFS_V4_RETAINED_COMMIT;
	memset(selected_current, 0xa5, sizeof(selected_current));
	retained_dir_sync_calls = 0;
	retained_dir_sync_cut = 2;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_select_checked_at(
				 &inputs, "inode", "temp-successor",
				 "temp-write-current", &manifest_linked,
				 &selection_visible, selected_current),
			 -EIO);
	ck_assert(manifest_linked);
	ck_assert(selection_visible);
	for (size_t i = 0; i < sizeof(selected_current); i++)
		ck_assert_uint_eq(selected_current[i], 0xa5);
	ck_assert_int_eq(
		reffs_v4_retained_lifecycle_current_plan(
			&f.inode, finalized_current, sizeof(finalized_current),
			finalized, finalized_len, committed, committed_len, 1,
			REFFS_V4_RETAINED_COMMIT, index, 1, committed_expected),
		0);
	assert_file_exact(f.dirfd, "CURRENT", committed_expected,
			  sizeof(committed_expected));
	retained_dir_sync_cut = 0;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_select_checked_at(
				 &inputs, "inode", "temp-successor",
				 "temp-write-current", &manifest_linked,
				 &selection_visible, selected_current),
			 0);
	ck_assert(!manifest_linked);
	ck_assert(selection_visible);
	ck_assert_mem_eq(selected_current, committed_expected,
			 sizeof(selected_current));
	ck_assert_int_eq(reffs_v4_retained_root_select_at(
				 f.dirfd, "inode", f.inode.store_id,
				 f.inode.super_id, f.inode.inode_no, 1, &inode,
				 &selected),
			 0);
	ck_assert_uint_eq(selected->rows[0].visible_id[0], 0x91);
	ck_assert_uint_eq(selected->rows[0].predecessor_id[0], 1);
	ck_assert_uint_eq(selected->rows[0].successor_phase, 0);
	reffs_v4_retained_manifest_free(selected);
	reffs_v4_retained_manifest_free(next);
	ck_assert_int_eq(unlinkat(f.dirfd, pending_name, 0), 0);
	ck_assert_int_eq(unlinkat(f.dirfd, finalized_name, 0), 0);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_refuses_guard_wrap)
{
	struct reffs_v4_retained_manifest *old = NULL, *next;
	struct reffs_v4_retained_current current;
	struct fixture f;
	const uint64_t index[] = { 0 };
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(
				 f.manifest, f.manifest_length, 1, &old),
			 0);
	old->rows[0].guard_generation = UINT32_MAX;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(old, f.manifest,
							   sizeof(f.manifest),
							   &f.manifest_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 f.current, sizeof(f.current), &current),
			 0);
	ck_assert_ptr_nonnull(
		SHA256(f.manifest, f.manifest_length, current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f.current),
			 0);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	publish_generation_id(&f, 0, 1, 0, UINT32_MAX, 2);
	next = one_pending_successor(&f);
	length = encode_one_pending_successor(&f, next, successor);
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(stage_checked_guard_indices(&f, successor, length,
						     index, 1, true, UINT32_MAX,
						     10, 10, &linked, planned),
			 -EOVERFLOW);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	for (size_t i = 0; i < sizeof(planned); i++)
		ck_assert_uint_eq(planned[i], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(old);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_refuses_wrong_object_predecessor)
{
	struct reffs_v4_retained_manifest *next;
	struct fixture f;
	const uint64_t index[] = { 0 };
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	publish_generation_id(&f, 0, 1, 0, 5, 2);
	publish_generation_id(&f, 0, 0x91, 0, 6, 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &f.inode, f.current,
				 sizeof(f.current), f.manifest,
				 f.manifest_length, 1),
			 0);
	next = one_pending_successor(&f);
	length = encode_one_pending_successor(&f, next, successor);
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(stage_checked_indices(&f, successor, length, index, 1,
					       &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	for (size_t i = 0; i < sizeof(planned); i++)
		ck_assert_uint_eq(planned[i], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	reffs_v4_retained_manifest_free(next);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_checked_stage_holds_existing_successor)
{
	struct reffs_v4_retained_manifest *old = NULL, *next;
	struct reffs_v4_retained_current current;
	struct fixture f;
	const uint64_t index[] = { 0 };
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(
				 f.manifest, f.manifest_length, 1, &old),
			 0);
	old->rows[0].successor_id[0] = 0x90;
	old->rows[0].successor_phase = 1;
	old->rows[0].guard_generation = 7;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(old, f.manifest,
							   sizeof(f.manifest),
							   &f.manifest_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 f.current, sizeof(f.current), &current),
			 0);
	ck_assert_ptr_nonnull(
		SHA256(f.manifest, f.manifest_length, current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, f.current),
			 0);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	publish_generation_id(&f, 0, 1, 0, 5, 2);
	publish_generation_id(&f, 0, 0x90, 1, 7, 1);
	publish_generation_id(&f, 0, 0x91, 1, 7, 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &f.inode, f.current,
				 sizeof(f.current), f.manifest,
				 f.manifest_length, 1),
			 0);
	next = one_pending_successor(&f);
	length = encode_one_pending_successor(&f, next, successor);
	memset(planned, 0xa5, sizeof(planned));
	ck_assert_int_eq(stage_checked_indices(&f, successor, length, index, 1,
					       &linked, planned),
			 -EOPNOTSUPP);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	for (size_t i = 0; i < sizeof(planned); i++)
		ck_assert_uint_eq(planned[i], 0xa5);
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	reffs_v4_retained_manifest_free(next);
	reffs_v4_retained_manifest_free(old);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_successor_stage_refuses_bad_basis_and_conflict)
{
	struct fixture f;
	const uint64_t indices[] = { 0, 1 }, invalid[] = { 0, 2 };
	uint8_t successor[300], bad_successor[300], planned[128], before[128];
	uint8_t bad_current[128];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	successor[length - 1] ^= 1;
	ck_assert_int_ne(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 0);
	ck_assert(!linked);
	successor[length - 1] ^= 1;
	ck_assert_int_eq(stage_successor(&f, successor, length, invalid, 2,
					 &linked, planned),
			 -EINVAL);
	ck_assert(!linked);
	memcpy(bad_current, f.current, sizeof(bad_current));
	bad_current[sizeof(bad_current) - 1] ^= 1;
	put_file(f.dirfd, "CURRENT", bad_current, sizeof(bad_current));
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	put_file(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	put_file(f.dirfd, selected_name, bad_current, sizeof(bad_current));
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	put_file(f.dirfd, selected_name, f.manifest, f.manifest_length);
	f.inode.phase = REFFS_V4_INODE_PREPARING;
	put_inode(&f);
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 -EALREADY);
	ck_assert(!linked);
	f.inode.phase = REFFS_V4_INODE_ENABLED;
	put_inode(&f);
	memcpy(bad_successor, successor, length);
	bad_successor[length - 1] ^= 1;
	put_file(f.dirfd, f.successor_name, bad_successor, length);
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_successor_stage_streams_large_manifest)
{
	struct fixture f;
	uint8_t successor[REFFS_V4_RETAINED_MANIFEST_HEADER +
			  60 * REFFS_V4_RETAINED_MANIFEST_ROW +
			  REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t planned[REFFS_V4_RETAINED_CURRENT_LEN];
	uint64_t indices[60];
	bool linked = false;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	for (uint32_t i = 0; i < 60; i++)
		indices[i] = i;
	length = successor_manifest_count(&f, 60, successor, sizeof(successor));
	ck_assert_uint_gt(length, 4096);
	ck_assert_int_eq(reffs_v4_retained_write_manifest_stage_at(
				 f.dirfd, "inode", "temp-successor",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no, f.current, sizeof(f.current),
				 f.manifest, f.manifest_length, successor,
				 length, 60, indices, 60, &linked, planned),
			 0);
	ck_assert(linked);
	linked = true;
	ck_assert_int_eq(reffs_v4_retained_write_manifest_stage_at(
				 f.dirfd, "inode", "temp-successor",
				 f.inode.store_id, f.inode.super_id,
				 f.inode.inode_no, f.current, sizeof(f.current),
				 f.manifest, f.manifest_length, successor,
				 length, 60, indices, 60, &linked, planned),
			 0);
	ck_assert(!linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_write_successor_stage_sync_stops_preserve_state)
{
	struct fixture f;
	const uint64_t indices[] = { 0, 1 };
	uint8_t successor[300], planned[128], before[128];
	bool linked = true;
	size_t length;

	fixture_init(&f, REFFS_V4_INODE_ENABLED);
	fixture_empty(&f);
	length = successor_manifest(&f, successor);
	memset(planned, 0xa5, sizeof(planned));
	memcpy(before, planned, sizeof(before));
	retained_file_sync_cut = 3;
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp-successor", F_OK, 0), 0);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), -1);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	ck_assert_int_eq(unlinkat(f.dirfd, "temp-successor", 0), 0);
	retained_file_sync_cut = 0;
	retained_file_sync_calls = 0;
	retained_dir_sync_cut = 1;
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 -EIO);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.successor_name, F_OK, 0), 0);
	ck_assert_mem_eq(planned, before, sizeof(planned));
	assert_file_exact(f.dirfd, "CURRENT", f.current, sizeof(f.current));
	retained_dir_sync_cut = 0;
	linked = true;
	ck_assert_int_eq(stage_successor(&f, successor, length, indices, 2,
					 &linked, planned),
			 0);
	ck_assert(!linked);
	ck_assert_mem_ne(planned, before, sizeof(planned));
	fixture_done(&f);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4-retained-root-file");
	TCase *cases = tcase_create("readback");
	SRunner *runner;
	int failures;

	tcase_add_test(cases, test_preparing_and_enabled_readback);
	tcase_add_test(cases, test_current_directed_selection);
	tcase_add_test(cases, test_missing_and_invalid_names_preserve_outputs);
	tcase_add_test(cases, test_nonregular_and_damaged_files_refuse);
	tcase_add_test(cases, test_identity_and_row_bound_refuse);
	tcase_add_test(cases, test_empty_root_enable_and_cold_retry);
	tcase_add_test(cases, test_nonempty_root_refuses_enable);
	tcase_add_test(cases, test_enable_file_sync_stop_retains_preparing);
	tcase_add_test(cases,
		       test_enable_directory_sync_stop_reports_visible_record);
	tcase_add_test(cases, test_enable_refuses_stale_inode_after_temp_sync);
	tcase_add_test(cases, test_initial_publication_and_exact_retry);
	tcase_add_test(cases, test_initial_publish_then_enable_offline);
	tcase_add_test(cases,
		       test_initial_publication_conflict_and_input_refusal);
	tcase_add_test(cases, test_initial_current_conflict_refuses_retry);
	tcase_add_test(cases, test_initial_manifest_file_sync_stop_and_retry);
	tcase_add_test(cases,
		       test_initial_manifest_directory_sync_stop_and_retry);
	tcase_add_test(cases,
		       test_initial_manifest_readback_sync_stop_and_retry);
	tcase_add_test(cases, test_initial_current_file_sync_stop_and_retry);
	tcase_add_test(cases,
		       test_initial_current_directory_sync_stop_and_retry);
	tcase_add_test(cases, test_write_successor_stage_and_exact_retry);
	tcase_add_test(cases, test_write_checked_stage_requires_all_references);
	tcase_add_test(cases,
		       test_write_checked_stage_reports_postlink_failure);
	tcase_add_test(
		cases,
		test_write_checked_requires_requested_owner_before_selection);
	tcase_add_test(
		cases,
		test_write_request_checked_selects_only_matching_successor);
	tcase_add_test(cases, test_write_result_selects_only_accepted_position);
	tcase_add_test(cases,
		       test_write_result_all_rejected_keeps_selected_root);
	tcase_add_test(cases,
		       test_write_result_zero_payload_keeps_selected_root);
	tcase_add_test(cases, test_write_checked_select_and_exact_retry);
	tcase_add_test(cases, test_write_current_select_post_replace_sync_stop);
	tcase_add_test(cases, test_write_checked_select_post_replace_sync_stop);
	tcase_add_test(cases, test_write_current_select_pre_replace_sync_stop);
	tcase_add_test(cases, test_write_checked_stage_first_guard_and_cas);
	tcase_add_test(cases,
		       test_write_checked_stage_committed_to_pending_only);
	tcase_add_test(cases, test_write_checked_stage_never_written_row);
	tcase_add_test(cases, test_lifecycle_candidate_owner_and_predecessor);
	tcase_add_test(
		cases,
		test_candidate_references_reject_duplicate_owner_within_row);
	tcase_add_test(cases,
		       test_candidate_references_owner_unique_across_rows);
	tcase_add_test(cases, test_lifecycle_candidate_rejects_duplicate_owner);
	tcase_add_test(cases, test_lifecycle_select_finalize_commit_and_retry);
	tcase_add_test(cases, test_write_checked_stage_refuses_guard_wrap);
	tcase_add_test(
		cases,
		test_write_checked_stage_refuses_wrong_object_predecessor);
	tcase_add_test(cases,
		       test_write_checked_stage_holds_existing_successor);
	tcase_add_test(
		cases,
		test_write_successor_stage_refuses_bad_basis_and_conflict);
	tcase_add_test(cases,
		       test_write_successor_stage_sync_stops_preserve_state);
	tcase_add_test(cases,
		       test_write_successor_stage_streams_large_manifest);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
