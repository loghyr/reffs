/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_retained_generation_file.h"

static bool fail_file_sync, fail_directory_sync;

int reffs_v4_retained_generation_sync_file(int fd)
{
	if (fail_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_retained_generation_sync_directory(int dirfd)
{
	if (fail_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

/* Independently serialized and sealed with the split CHUNK CRC32 input. */
static const char literal_hex[] =
	"5246563447454e5200000001000000980102030405060708090a0b0c0d0e0f"
	"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f30"
	"3132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f50"
	"0000000000000011000000000000000300000007000000080000000000000009"
	"0000000a0000000b0000000c0000000100000004000000037b76dfccaabbcc"
	"5d6a099e87c17940c812cda1a7819c3f4d7364b7b2ab6e90c50e8307636f178d";

struct file_fixture {
	char path[64];
	char name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	char second_name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];
	int dirfd;
	uint8_t bytes[191];
	struct reffs_v4_retained_manifest *manifest;
};

static uint8_t nibble(char c)
{
	return c <= '9' ? (uint8_t)(c - '0') : (uint8_t)(c - 'a' + 10);
}

static void fixture_init(struct file_fixture *f)
{
	struct reffs_v4_retained_generation decoded;

	memset(f, 0, sizeof(*f));
	strcpy(f->path, "/tmp/reffs-v4-retained-generation-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->path));
	f->dirfd = open(f->path, O_RDONLY | O_CLOEXEC | O_DIRECTORY);
	ck_assert_int_ge(f->dirfd, 0);
	ck_assert_uint_eq(strlen(literal_hex), sizeof(f->bytes) * 2);
	for (size_t i = 0; i < sizeof(f->bytes); i++)
		f->bytes[i] = nibble(literal_hex[2 * i]) << 4 |
			      nibble(literal_hex[2 * i + 1]);
	ck_assert_int_eq(reffs_v4_retained_generation_decode(
				 f->bytes, sizeof(f->bytes), &decoded),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(
				 decoded.generation_id, f->name),
			 0);
	f->manifest =
		calloc(1, sizeof(*f->manifest) + sizeof(f->manifest->rows[0]));
	ck_assert_ptr_nonnull(f->manifest);
	memcpy(f->manifest->store_id, decoded.store_id, 16);
	memcpy(f->manifest->super_id, decoded.super_id, 16);
	memcpy(f->manifest->file_id, decoded.file_id, 16);
	f->manifest->inode_no = decoded.inode_no;
	f->manifest->nominal_stride = 3;
	f->manifest->checksum_algorithm = CHECKSUM_ALG_CRC32;
	f->manifest->high_water = 4;
	f->manifest->count = 1;
	f->manifest->rows[0].index = decoded.index;
	memcpy(f->manifest->rows[0].visible_id, decoded.generation_id, 16);
}

static void fixture_done(struct file_fixture *f)
{
	(void)unlinkat(f->dirfd, f->name, 0);
	if (f->second_name[0])
		(void)unlinkat(f->dirfd, f->second_name, 0);
	(void)unlinkat(f->dirfd, "temp", 0);
	(void)unlinkat(f->dirfd, "temp2", 0);
	ck_assert_int_eq(close(f->dirfd), 0);
	ck_assert_int_eq(rmdir(f->path), 0);
	free(f->manifest);
	fail_file_sync = false;
	fail_directory_sync = false;
}

static void reseal(uint8_t *bytes, size_t length)
{
	static const char domain[] = "REFFS-V4-RETAINED-GENERATION";
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int written = 0;

	ck_assert_ptr_nonnull(ctx);
	ck_assert(EVP_DigestInit_ex(ctx, EVP_sha256(), NULL));
	ck_assert(EVP_DigestUpdate(ctx, domain, sizeof(domain) - 1));
	ck_assert(EVP_DigestUpdate(ctx, bytes, length - 32));
	ck_assert(EVP_DigestFinal_ex(ctx, bytes + length - 32, &written));
	ck_assert_uint_eq(written, 32);
	EVP_MD_CTX_free(ctx);
}

START_TEST(test_publish_reopen_and_exact_retry)
{
	struct file_fixture f;
	struct reffs_v4_retained_generation decoded = { 0 };
	uint8_t *loaded = NULL;
	size_t length = 0;
	bool linked = false;

	fixture_init(&f);
	ck_assert_str_eq(f.name, "generation-3132333435363738393a3b3c3d3e3f40");
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_retained_generation_read_join_at(
				 f.dirfd, f.manifest, 3,
				 REFFS_V4_RETAINED_VISIBLE, &loaded, &length,
				 &decoded),
			 0);
	ck_assert_uint_eq(length, sizeof(f.bytes));
	ck_assert_mem_eq(loaded, f.bytes, length);
	ck_assert_ptr_eq(decoded.payload, loaded + 156);
	free(loaded);
	linked = true;
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp2", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp2", F_OK, 0), -1);
	fixture_done(&f);
}
END_TEST

static void
candidate_encode(struct file_fixture *f, struct reffs_v4_inode_record *inode,
		 uint8_t current_bytes[REFFS_V4_RETAINED_CURRENT_LEN],
		 uint8_t manifest_bytes[REFFS_V4_RETAINED_MANIFEST_HEADER +
					2 * REFFS_V4_RETAINED_MANIFEST_ROW +
					REFFS_V4_RETAINED_MANIFEST_SEAL],
		 size_t *manifest_length)
{
	struct reffs_v4_retained_current current = { 0 };

	f->manifest->manifest_id[0] = 0x71;
	f->manifest->sequence = 2;
	f->manifest->rows[0].visible_phase = 3;
	memset(inode, 0, sizeof(*inode));
	memcpy(inode->store_id, f->manifest->store_id, 16);
	memcpy(inode->super_id, f->manifest->super_id, 16);
	memcpy(inode->file_id, f->manifest->file_id, 16);
	inode->inode_no = f->manifest->inode_no;
	inode->phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 f->manifest, manifest_bytes,
				 REFFS_V4_RETAINED_MANIFEST_HEADER +
					 2 * REFFS_V4_RETAINED_MANIFEST_ROW +
					 REFFS_V4_RETAINED_MANIFEST_SEAL,
				 manifest_length),
			 0);
	memcpy(current.store_id, inode->store_id, 16);
	memcpy(current.file_id, inode->file_id, 16);
	memcpy(current.manifest_id, f->manifest->manifest_id, 16);
	current.sequence = f->manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(manifest_bytes, *manifest_length,
				     current.manifest_digest));
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
}

static void candidate_active_guard(struct file_fixture *f)
{
	struct reffs_v4_retained_generation generation;
	chunk_guard4 guard;
	chunk_owner4 owner;
	uint8_t bytes[sizeof(f->bytes)];
	size_t length = 0;

	ck_assert_int_eq(reffs_v4_retained_generation_decode(
				 f->bytes, sizeof(f->bytes), &generation),
			 0);
	generation.guard_client = generation.owner_client;
	guard.cg_gen_id = generation.guard_gen;
	guard.cg_client_id = generation.guard_client;
	owner.co_cohort_id = generation.owner_cohort;
	owner.co_client_id = generation.owner_client;
	owner.co_id = generation.owner_id;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 generation.algorithm, &guard, &owner,
				 generation.payload_id, generation.payload,
				 generation.payload_len, generation.checksum,
				 &generation.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(
				 &generation, bytes, sizeof(bytes), &length),
			 0);
	ck_assert_uint_eq(length, sizeof(bytes));
	memcpy(f->bytes, bytes, length);
	f->manifest->rows[0].guard_generation = generation.guard_gen;
	f->manifest->rows[0].guard_writer = generation.guard_client;
}

START_TEST(test_candidate_references_require_all_joined_objects)
{
	struct file_fixture f;
	struct reffs_v4_inode_record inode;
	uint8_t current[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t manifest[REFFS_V4_RETAINED_MANIFEST_HEADER +
			 2 * REFFS_V4_RETAINED_MANIFEST_ROW +
			 REFFS_V4_RETAINED_MANIFEST_SEAL];
	size_t length = 0;
	bool linked = false;
	int fd;

	fixture_init(&f);
	candidate_active_guard(&f);
	candidate_encode(&f, &inode, current, manifest, &length);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 -EBADMSG);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 0);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	f.manifest->rows[0].guard_generation++;
	candidate_encode(&f, &inode, current, manifest, &length);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 -EBADMSG);
	f.manifest->rows[0].guard_generation--;
	f.manifest->rows[0].guard_writer++;
	candidate_encode(&f, &inode, current, manifest, &length);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 -EBADMSG);
	f.manifest->rows[0].guard_writer--;
	f.manifest->rows[0].successor_id[0] = 0x41;
	f.manifest->rows[0].successor_phase = 1;
	candidate_encode(&f, &inode, current, manifest, &length);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 -EBADMSG);
	memset(f.manifest->rows[0].successor_id, 0, 16);
	f.manifest->rows[0].successor_phase = 0;
	f.manifest->rows[0].predecessor_id[0] = 0x42;
	candidate_encode(&f, &inode, current, manifest, &length);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 -EBADMSG);
	memset(f.manifest->rows[0].predecessor_id, 0, 16);
	candidate_encode(&f, &inode, current, manifest, &length);
	fd = openat(f.dirfd, f.name, O_RDWR | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "x", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 1),
			 -EBADMSG);
	fixture_done(&f);
}
END_TEST

START_TEST(test_candidate_references_multirow_identity_and_selector)
{
	struct file_fixture f;
	struct reffs_v4_retained_generation second;
	struct reffs_v4_inode_record inode;
	uint8_t current[REFFS_V4_RETAINED_CURRENT_LEN];
	uint8_t manifest[REFFS_V4_RETAINED_MANIFEST_HEADER +
			 2 * REFFS_V4_RETAINED_MANIFEST_ROW +
			 REFFS_V4_RETAINED_MANIFEST_SEAL];
	uint8_t object[256], wrong[REFFS_V4_RETAINED_CURRENT_LEN];
	size_t length = 0, object_length = 0;
	bool linked = false;
	int fd;

	fixture_init(&f);
	candidate_active_guard(&f);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_decode(
				 f.bytes, sizeof(f.bytes), &second),
			 0);
	second.index = 4;
	second.generation_id[0] ^= 1;
	second.owner_id++;
	chunk_guard4 guard = {
		.cg_gen_id = second.guard_gen,
		.cg_client_id = second.guard_client,
	};
	chunk_owner4 owner = {
		.co_cohort_id = second.owner_cohort,
		.co_client_id = second.owner_client,
		.co_id = second.owner_id,
	};
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 second.algorithm, &guard, &owner,
				 second.payload_id, second.payload,
				 second.payload_len, second.checksum,
				 &second.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&second, object,
							     sizeof(object),
							     &object_length),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_name(second.generation_id,
							   f.second_name),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp2", object, object_length,
				 &linked),
			 0);
	f.manifest =
		realloc(f.manifest,
			sizeof(*f.manifest) + 2 * sizeof(f.manifest->rows[0]));
	ck_assert_ptr_nonnull(f.manifest);
	memset(&f.manifest->rows[1], 0, sizeof(f.manifest->rows[1]));
	f.manifest->rows[1].index = 4;
	f.manifest->rows[1].visible_phase = 3;
	f.manifest->rows[1].guard_generation = second.guard_gen;
	f.manifest->rows[1].guard_writer = second.guard_client;
	memcpy(f.manifest->rows[1].visible_id, second.generation_id, 16);
	f.manifest->high_water = 5;
	f.manifest->count = 2;
	candidate_encode(&f, &inode, current, manifest, &length);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 2),
			 0);
	ck_assert_int_eq(faccessat(f.dirfd, "CURRENT", F_OK, 0), -1);
	memcpy(wrong, current, sizeof(wrong));
	wrong[40] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, wrong, sizeof(wrong),
				 manifest, length, 2),
			 -EBADMSG);
	inode.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 2),
			 -EBADMSG);
	inode.file_id[0] ^= 1;
	second.owner_client ^= 1;
	owner.co_client_id = second.owner_client;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 second.algorithm, &guard, &owner,
				 second.payload_id, second.payload,
				 second.payload_len, second.checksum,
				 &second.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&second, object,
							     sizeof(object),
							     &object_length),
			 0);
	fd = openat(f.dirfd, f.second_name, O_WRONLY | O_TRUNC | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, object, object_length), object_length);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 2),
			 -EBADMSG);
	second.owner_client ^= 1;
	owner.co_client_id = second.owner_client;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 second.algorithm, &guard, &owner,
				 second.payload_id, second.payload,
				 second.payload_len, second.checksum,
				 &second.checksum_len),
			 0);
	second.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&second, object,
							     sizeof(object),
							     &object_length),
			 0);
	fd = openat(f.dirfd, f.second_name, O_WRONLY | O_TRUNC | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, object, object_length), object_length);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 2),
			 -EBADMSG);
	ck_assert_int_eq(unlinkat(f.dirfd, f.second_name, 0), 0);
	ck_assert_int_eq(symlinkat("/dev/null", f.dirfd, f.second_name), 0);
	ck_assert_int_ne(reffs_v4_retained_candidate_references_check_at(
				 f.dirfd, &inode, current, sizeof(current),
				 manifest, length, 2),
			 0);
	fixture_done(&f);
}
END_TEST

START_TEST(test_missing_short_symlink_and_parent_refusals)
{
	struct file_fixture f;
	struct reffs_v4_retained_generation decoded = { .inode_no = 99 };
	uint8_t *loaded = (uint8_t *)1;
	size_t length = 77;
	int fd;

	fixture_init(&f);
	ck_assert_int_eq(reffs_v4_retained_generation_read_join_at(
				 f.dirfd, f.manifest, 3,
				 REFFS_V4_RETAINED_VISIBLE, &loaded, &length,
				 &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(loaded, (uint8_t *)1);
	ck_assert_uint_eq(length, 77);
	ck_assert_uint_eq(decoded.inode_no, 99);
	ck_assert_int_eq(symlinkat("/dev/null", f.dirfd, f.name), 0);
	ck_assert_int_ne(reffs_v4_retained_generation_read_join_at(
				 f.dirfd, f.manifest, 3,
				 REFFS_V4_RETAINED_VISIBLE, &loaded, &length,
				 &decoded),
			 0);
	ck_assert_int_eq(unlinkat(f.dirfd, f.name, 0), 0);
	fd = openat(f.dirfd, f.name, O_CREAT | O_EXCL | O_WRONLY, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, f.bytes, 20), 20);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_ne(reffs_v4_retained_generation_read_join_at(
				 f.dirfd, f.manifest, 3,
				 REFFS_V4_RETAINED_VISIBLE, &loaded, &length,
				 &decoded),
			 0);
	ck_assert_int_eq(unlinkat(f.dirfd, f.name, 0), 0);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &(bool){ false }),
			 0);
	f.manifest->file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_generation_read_join_at(
				 f.dirfd, f.manifest, 3,
				 REFFS_V4_RETAINED_VISIBLE, &loaded, &length,
				 &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(loaded, (uint8_t *)1);
	ck_assert_uint_eq(length, 77);
	ck_assert_uint_eq(decoded.inode_no, 99);
	fixture_done(&f);
}
END_TEST

START_TEST(test_conflicting_final_and_bad_source_refused)
{
	struct file_fixture f;
	uint8_t changed[191], readback[191];
	bool linked = false;
	int fd;

	fixture_init(&f);
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	memcpy(changed, f.bytes, sizeof(changed));
	changed[80] ^= 1;
	reseal(changed, sizeof(changed));
	linked = true;
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp2", changed, sizeof(changed),
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	fd = openat(f.dirfd, f.name, O_RDONLY | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, readback, sizeof(readback)),
			 sizeof(readback));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_mem_eq(readback, f.bytes, sizeof(readback));
	changed[156] ^= 1;
	ck_assert_int_ne(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp2", changed, sizeof(changed),
				 &linked),
			 0);
	ck_assert(!linked);
	fixture_done(&f);
}
END_TEST

START_TEST(test_sync_failures_preserve_visibility_status)
{
	struct file_fixture f;
	bool linked = true;

	fixture_init(&f);
	fail_file_sync = true;
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 -EIO);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.name, F_OK, 0), -1);
	ck_assert_int_eq(faccessat(f.dirfd, "temp", F_OK, 0), 0);
	fail_file_sync = false;
	ck_assert_int_eq(unlinkat(f.dirfd, "temp", 0), 0);
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp2", f.bytes, sizeof(f.bytes),
				 &linked),
			 -EIO);
	ck_assert(linked);
	ck_assert_int_eq(faccessat(f.dirfd, f.name, F_OK, 0), 0);
	fail_directory_sync = false;
	linked = true;
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	ck_assert(!linked);
	fail_directory_sync = true;
	ck_assert_int_eq(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 -EIO);
	ck_assert(!linked);
	fail_directory_sync = false;
	fixture_done(&f);
}
END_TEST

START_TEST(test_publish_refuses_symlink_final)
{
	struct file_fixture f;
	bool linked = true;

	fixture_init(&f);
	ck_assert_int_eq(symlinkat("/dev/null", f.dirfd, f.name), 0);
	ck_assert_int_ne(reffs_v4_retained_generation_publish_at(
				 f.dirfd, "temp", f.bytes, sizeof(f.bytes),
				 &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(f.dirfd, "temp", F_OK, 0), -1);
	fixture_done(&f);
}
END_TEST

START_TEST(test_name_refusal_keeps_output)
{
	uint8_t zero_id[16] = { 0 };
	char name[REFFS_V4_RETAINED_GENERATION_NAME_LEN];

	memset(name, 'x', sizeof(name));
	ck_assert_int_eq(reffs_v4_retained_generation_name(zero_id, name),
			 -EINVAL);
	for (size_t i = 0; i < sizeof(name); i++)
		ck_assert_uint_eq(name[i], 'x');
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 retained generation files");
	TCase *cases = tcase_create("offline publication and cold read");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_publish_reopen_and_exact_retry);
	tcase_add_test(cases, test_missing_short_symlink_and_parent_refusals);
	tcase_add_test(cases, test_conflicting_final_and_bad_source_refused);
	tcase_add_test(cases, test_sync_failures_preserve_visibility_status);
	tcase_add_test(cases, test_publish_refuses_symlink_final);
	tcase_add_test(cases, test_name_refusal_keeps_output);
	tcase_add_test(cases,
		       test_candidate_references_require_all_joined_objects);
	tcase_add_test(
		cases,
		test_candidate_references_multirow_identity_and_selector);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
