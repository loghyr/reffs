/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/layout_segment.h"
#include "reffs/super_block.h"
#include "reffs/v1_policy_transition.h"
#include "reffs/v2_policy_io.h"
#include "reffs/v2_registry_codec.h"
#include "reffs/v2_registry_io.h"

#define TWO_BYTES                                                        \
	(REFFS_V2_REGISTRY_HEADER_LEN +                                  \
	 2 * (REFFS_V2_REGISTRY_ENTRY_LEN + REFFS_V2_REGISTRY_REF_LEN) + \
	 REFFS_V2_REGISTRY_SEAL_LEN)

struct fixture {
	char path[64];
	char names[2][REFFS_V2_POLICY_NAME_LEN];
	int dirfd;
	struct sb_registry_entry entries[2];
	struct reffs_v2_registry_policy_ref refs[2];
	struct reffs_v2_policy_record policies[2];
	uint8_t bytes[TWO_BYTES];
	size_t length;
};

static void fixture_init(struct fixture *f)
{
	memset(f, 0, sizeof(*f));
	strcpy(f->path, "/tmp/reffs-v2-registry-XXXXXX");
	ck_assert_ptr_nonnull(mkdtemp(f->path));
	f->dirfd = open(f->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(f->dirfd, 0);
	for (unsigned int i = 0; i < 2; i++) {
		struct sb_registry_entry *entry = &f->entries[i];
		struct reffs_v2_policy_record *policy = &f->policies[i];
		struct reffs_v2_registry_policy_ref *ref = &f->refs[i];
		uint8_t encoded[REFFS_V2_POLICY_MAX_LEN];
		size_t written;

		entry->sre_id = 17 + i;
		entry->sre_uuid[0] = 0x10 + i;
		entry->sre_uuid[15] = 0x20 + i;
		strcpy(entry->sre_path, i ? "/v2b" : "/v2a");
		entry->sre_state = SB_CREATED;
		entry->sre_storage_type = REFFS_STORAGE_RAM;
		entry->sre_layout_types = SB_LAYOUT_FLEX_FILES_V2;
		entry->sre_nflavors = 1;
		entry->sre_flavors[0] = REFFS_AUTH_SYS;
		entry->sre_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32;
		entry->sre_default_coding.cs_encoding_type =
			REFFS_ENCODING_REPLICATED;
		entry->sre_default_coding.cs_k = 2;

		policy->sb_id = entry->sre_id;
		memcpy(policy->super_id, entry->sre_uuid, 16);
		policy->generation_id[0] = 0x30 + i;
		policy->generation_id[15] = 0x40 + i;
		policy->count = 1;
		strcpy(policy->rules[0].match, "*");
		policy->rules[0].nflavors = 1;
		policy->rules[0].flavors[0] = REFFS_AUTH_SYS;
		ref->mode = REFFS_V2_POLICY_SIDECAR;
		memcpy(ref->generation_id, policy->generation_id, 16);
		ck_assert_int_eq(reffs_v2_policy_encode(policy, encoded,
							sizeof(encoded),
							&written),
				 0);
		ref->sidecar_len = written;
		memcpy(ref->digest, encoded + written - sizeof(ref->digest),
		       sizeof(ref->digest));
		ck_assert_int_eq(reffs_v2_policy_name(policy, f->names[i],
						      sizeof(f->names[i])),
				 0);
	}
	ck_assert_int_eq(reffs_v2_registry_encode(f->entries, f->refs, 2, 19,
						  f->bytes, sizeof(f->bytes),
						  &f->length),
			 0);
}

static void fixture_done(struct fixture *f)
{
	const char *names[] = {
		f->names[0],	  f->names[1],	  "superblocks.registry",
		"registry-stage", "stage-a",	  "stage-b",
		"sb_17.clients",  "sb_18.clients"
	};

	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (unlinkat(f->dirfd, names[i], 0) < 0)
			ck_assert_int_eq(errno, ENOENT);
	}
	ck_assert_int_eq(close(f->dirfd), 0);
	ck_assert_int_eq(rmdir(f->path), 0);
}

static void publish_policy(struct fixture *f, unsigned int i)
{
	bool linked = false;

	ck_assert_int_eq(reffs_v2_policy_publish_at(f->dirfd,
						    i ? "stage-b" : "stage-a",
						    &f->policies[i], &linked),
			 0);
	ck_assert(linked);
}

static void write_registry(struct fixture *f, size_t length)
{
	int fd = openat(f->dirfd, "superblocks.registry",
			O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, f->bytes, length), length);
	ck_assert_int_eq(close(fd), 0);
}

static void write_v1_registry(struct fixture *f, uint8_t digest[32])
{
	struct sb_registry_header header = {
		.srh_magic = SB_REGISTRY_MAGIC,
		.srh_version = SB_REGISTRY_VERSION,
		.srh_count = 2,
		.srh_next_id = 19,
	};
	uint8_t bytes[sizeof(header) + sizeof(f->entries)];
	int fd;

	memcpy(bytes, &header, sizeof(header));
	memcpy(bytes + sizeof(header), f->entries, sizeof(f->entries));
	ck_assert_ptr_nonnull(SHA256(bytes, sizeof(bytes), digest));
	fd = openat(f->dirfd, "superblocks.registry",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, bytes, sizeof(bytes)), sizeof(bytes));
	ck_assert_int_eq(close(fd), 0);
}

static void write_v1_rules_for(struct fixture *f, uint64_t id, uint32_t count,
			       const struct sb_registry_client_rule *rule)
{
	char name[64];
	int fd;

	ck_assert_int_lt(snprintf(name, sizeof(name), "sb_%llu.clients",
				  (unsigned long long)id),
			 sizeof(name));
	fd = openat(f->dirfd, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC,
		    0600);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, &count, sizeof(count)), sizeof(count));
	if (rule)
		ck_assert_int_eq(write(fd, rule, sizeof(*rule)), sizeof(*rule));
	ck_assert_int_eq(close(fd), 0);
}

static void write_v1_rules(struct fixture *f, uint32_t count,
			   const struct sb_registry_client_rule *rule)
{
	write_v1_rules_for(f, 17, count, rule);
}

static void
assert_policy_unpublished(const struct reffs_v2_policy_record *policy,
			  const struct reffs_v2_registry_policy_ref *ref)
{
	for (size_t i = 0; i < sizeof(*policy); i++)
		ck_assert_uint_eq(((const uint8_t *)policy)[i], 0xa5);
	for (size_t i = 0; i < sizeof(*ref); i++)
		ck_assert_uint_eq(((const uint8_t *)ref)[i], 0xa5);
}

static bool fail_marker_dirsync;
static bool fail_marker_filesync;
static bool fail_marker_replace;
static bool corrupt_marker_final;
static bool corrupt_marker_temp;

int reffs_v2_registry_marker_sync_file(int fd)
{
	uint8_t damage = 0xff;

	if (fail_marker_filesync) {
		errno = EIO;
		return -1;
	}
	if (fsync(fd) < 0)
		return -1;
	if (!corrupt_marker_temp)
		return 0;
	if (pwrite(fd, &damage, 1, REFFS_V2_REGISTRY_HEADER_LEN) != 1)
		return -1;
	return fsync(fd);
}

int reffs_v2_registry_marker_sync_directory(int dirfd)
{
	if (fail_marker_dirsync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v2_registry_marker_replace(int dirfd, const char *temp_name)
{
	int fd;
	uint8_t damage = 0xff;

	if (fail_marker_replace) {
		errno = EIO;
		return -1;
	}
	if (renameat(dirfd, temp_name, dirfd, "superblocks.registry") < 0)
		return -1;
	if (corrupt_marker_final) {
		fd = openat(dirfd, "superblocks.registry",
			    O_WRONLY | O_CLOEXEC);
		ck_assert_int_ge(fd, 0);
		ck_assert_int_eq(pwrite(fd, &damage, 1,
					REFFS_V2_REGISTRY_HEADER_LEN),
				 1);
		ck_assert_int_eq(close(fd), 0);
	}
	return 0;
}

static void assert_unpublished(const struct sb_registry_entry *entries,
			       const struct reffs_v2_registry_policy_ref *refs,
			       uint32_t count, uint32_t next_id)
{
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(next_id, 99);
	for (size_t i = 0; i < 2 * sizeof(*entries); i++)
		ck_assert_uint_eq(((const uint8_t *)entries)[i], 0xa5);
	for (size_t i = 0; i < 2 * sizeof(*refs); i++)
		ck_assert_uint_eq(((const uint8_t *)refs)[i], 0xa5);
}

START_TEST(test_full_join_and_old_reader_refusal)
{
	struct fixture f;
	struct sb_registry_entry entries[2] = { 0 };
	struct reffs_v2_registry_policy_ref refs[2] = { 0 };
	uint32_t count = 0, next_id = 0;
	int fd;

	fixture_init(&f);
	ck_assert_uint_eq(f.length, TWO_BYTES);
	ck_assert_uint_eq(f.bytes[0], 0x53); /* SBRG, big endian */
	ck_assert_uint_eq(f.bytes[1], 0x42);
	ck_assert_uint_eq(f.bytes[2], 0x52);
	ck_assert_uint_eq(f.bytes[3], 0x47);
	ck_assert_uint_eq(f.bytes[7], REFFS_V2_REGISTRY_VERSION);
	ck_assert_uint_eq(f.bytes[11], 2);
	ck_assert_uint_eq(f.bytes[15], 19);
	ck_assert_uint_eq(f.bytes[REFFS_V2_REGISTRY_HEADER_LEN + 7], 17);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	ck_assert_int_eq(reffs_v2_registry_decode(f.bytes, f.length, entries,
						  refs, 2, &count, &next_id),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(next_id, 19);
	ck_assert_int_eq(reffs_v2_registry_join_policies_at(
				 f.dirfd, f.bytes, f.length, entries, refs, 2,
				 &count, &next_id),
			 0);
	ck_assert_uint_eq(entries[1].sre_id, 18);
	ck_assert_uint_eq(refs[1].mode, REFFS_V2_POLICY_SIDECAR);
	fd = openat(f.dirfd, "superblocks.registry",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, f.bytes, f.length), f.length);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(sb_registry_load(f.path), -EINVAL);
	fixture_done(&f);
}
END_TEST

START_TEST(test_all_sidecars_required_before_publication)
{
	struct fixture f;
	struct sb_registry_entry entries[2];
	struct reffs_v2_registry_policy_ref refs[2];
	uint32_t count = 99, next_id = 99;
	int fd;
	uint8_t damage = 1;

	fixture_init(&f);
	publish_policy(&f, 0);
	memset(entries, 0xa5, sizeof(entries));
	memset(refs, 0xa5, sizeof(refs));
	ck_assert_int_eq(reffs_v2_registry_join_policies_at(
				 f.dirfd, f.bytes, f.length, entries, refs, 2,
				 &count, &next_id),
			 -ENOENT);
	assert_unpublished(entries, refs, count, next_id);
	publish_policy(&f, 1);
	fd = openat(f.dirfd, f.names[1], O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &damage, 1, 56), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v2_registry_join_policies_at(
				 f.dirfd, f.bytes, f.length, entries, refs, 2,
				 &count, &next_id),
			 -EBADMSG);
	assert_unpublished(entries, refs, count, next_id);
	fixture_done(&f);
}
END_TEST

START_TEST(test_format_and_reference_refusal)
{
	struct fixture f;
	struct sb_registry_entry entries[2];
	struct reffs_v2_registry_policy_ref refs[2];
	uint8_t changed[TWO_BYTES];
	uint32_t count = 99, next_id = 99;
	size_t written = 77;

	fixture_init(&f);
	memset(entries, 0xa5, sizeof(entries));
	memset(refs, 0xa5, sizeof(refs));
	f.entries[1].sre_id = f.entries[0].sre_id;
	ck_assert_int_eq(reffs_v2_registry_encode(f.entries, f.refs, 2, 19,
						  changed, sizeof(changed),
						  &written),
			 -EBADMSG);
	ck_assert_uint_eq(written, 77);
	f.entries[1].sre_id = 18;
	memcpy(changed, f.bytes, f.length);
	changed[4] ^= 1; /* version */
	ck_assert_int_eq(reffs_v2_registry_decode(changed, f.length, entries,
						  refs, 2, &count, &next_id),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v2_registry_decode(f.bytes, f.length - 1,
						  entries, refs, 2, &count,
						  &next_id),
			 -EBADMSG);
	memcpy(changed, f.bytes, f.length);
	changed[REFFS_V2_REGISTRY_HEADER_LEN + 7] ^= 1;
	ck_assert_int_eq(reffs_v2_registry_decode(changed, f.length, entries,
						  refs, 2, &count, &next_id),
			 -EBADMSG);
	assert_unpublished(entries, refs, count, next_id);
	f.refs[1].sidecar_len++;
	ck_assert_int_eq(reffs_v2_registry_encode(f.entries, f.refs, 2, 19,
						  changed, sizeof(changed),
						  &written),
			 0);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	ck_assert_int_eq(reffs_v2_registry_join_policies_at(
				 f.dirfd, changed, written, entries, refs, 2,
				 &count, &next_id),
			 -EBADMSG);
	assert_unpublished(entries, refs, count, next_id);
	fixture_done(&f);
}
END_TEST

START_TEST(test_empty_policy_needs_no_sidecar)
{
	struct fixture f;
	struct sb_registry_entry entries[2] = { 0 };
	struct reffs_v2_registry_policy_ref refs[2] = { 0 };
	uint32_t count = 0, next_id = 0;

	fixture_init(&f);
	f.entries[1].sre_nflavors = 0;
	f.entries[1].sre_flavors[0] = 0;
	memset(&f.refs[1], 0, sizeof(f.refs[1]));
	ck_assert_int_eq(reffs_v2_registry_encode(f.entries, f.refs, 2, 19,
						  f.bytes, sizeof(f.bytes),
						  &f.length),
			 0);
	publish_policy(&f, 0);
	ck_assert_int_eq(reffs_v2_registry_join_policies_at(
				 f.dirfd, f.bytes, f.length, entries, refs, 2,
				 &count, &next_id),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(next_id, 19);
	ck_assert_uint_eq(entries[1].sre_nflavors, 0);
	ck_assert_uint_eq(refs[1].mode, REFFS_V2_POLICY_EMPTY);
	fixture_done(&f);
}
END_TEST

START_TEST(test_independent_empty_registry_vector)
{
	/* Python struct.pack('!6I', magic, 2, 0, 3, 4700, 56), SHA-256. */
	static const uint8_t expected[] = {
		0x53, 0x42, 0x52, 0x47, 0,    0,    0,	  2,	0,    0,
		0,    0,    0,	  0,	0,    3,    0,	  0,	0x12, 0x5c,
		0,    0,    0,	  0x38, 0xb0, 0x03, 0xa0, 0xb1, 0x9f, 0x2e,
		0xb8, 0x68, 0xc7, 0x3a, 0xc1, 0xfc, 0x04, 0xbd, 0x05, 0x1e,
		0x79, 0x30, 0x61, 0x23, 0x9f, 0x8a, 0x46, 0x21, 0xe9, 0xf3,
		0x62, 0xb6, 0x40, 0xba, 0x91, 0x4f,
	};
	uint8_t bytes[sizeof(expected)] = { 0 };
	uint32_t count = 99, next_id = 99;
	size_t written = 0;

	ck_assert_int_eq(reffs_v2_registry_encode(NULL, NULL, 0, 3, bytes,
						  sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(expected));
	ck_assert_mem_eq(bytes, expected, sizeof(expected));
	ck_assert_int_eq(reffs_v2_registry_decode(expected, sizeof(expected),
						  NULL, NULL, 0, &count,
						  &next_id),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(next_id, 3);
	bytes[55] ^= 1; /* Footer damage with an otherwise valid header. */
	ck_assert_int_eq(reffs_v2_registry_decode(bytes, sizeof(bytes), NULL,
						  NULL, 0, &count, &next_id),
			 -EBADMSG);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(next_id, 3);
}
END_TEST

START_TEST(test_independent_nonempty_registry_vector)
{
	static const uint8_t expected_digest[32] = {
		0x34, 0x70, 0x7a, 0x45, 0x9b, 0xb0, 0x09, 0x40,
		0xd0, 0xb4, 0x93, 0x06, 0x90, 0x3e, 0xf9, 0xab,
		0xf3, 0x6c, 0x3e, 0xd2, 0xe4, 0x9a, 0x22, 0x24,
		0xb7, 0x93, 0x13, 0x4c, 0xfe, 0x43, 0xf5, 0xce,
	};
	struct sb_registry_entry entry = { 0 };
	struct reffs_v2_registry_policy_ref ref = { 0 };
	uint8_t bytes[REFFS_V2_REGISTRY_HEADER_LEN + REFFS_V2_REGISTRY_ENTRY_LEN +
		      REFFS_V2_REGISTRY_REF_LEN + REFFS_V2_REGISTRY_SEAL_LEN];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	size_t written = 0;

	entry.sre_id = 17;
	entry.sre_uuid[0] = 0x10;
	entry.sre_uuid[15] = 0x20;
	entry.sre_layout_types = SB_LAYOUT_FLEX_FILES_V2;
	entry.sre_nflavors = 1;
	entry.sre_flavors[0] = REFFS_AUTH_SYS;
	entry.sre_checksum_algorithm = LAYOUT_CHECKSUM_ALG_CRC32;
	entry.sre_default_coding.cs_encoding_type = REFFS_ENCODING_REPLICATED;
	entry.sre_default_coding.cs_k = 2;
	strcpy(entry.sre_path, "/v2a");
	ref.mode = REFFS_V2_POLICY_SIDECAR;
	ref.sidecar_len = 256;
	ref.generation_id[0] = 0x30;
	ref.generation_id[15] = 0x40;
	for (size_t i = 0; i < sizeof(ref.digest); i++)
		ref.digest[i] = i;
	ck_assert_int_eq(reffs_v2_registry_encode(&entry, &ref, 1, 18, bytes,
						  sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_ptr_nonnull(SHA256(bytes, written, digest));
	ck_assert_mem_eq(digest, expected_digest, sizeof(digest));
}
END_TEST

START_TEST(test_cold_file_read_and_full_join)
{
	struct fixture f;
	struct sb_registry_entry entries[2];
	struct reffs_v2_registry_policy_ref refs[2];
	uint32_t count = 99, next_id = 99;

	fixture_init(&f);
	memset(entries, 0xa5, sizeof(entries));
	memset(refs, 0xa5, sizeof(refs));
	write_registry(&f, f.length);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 -ENOENT);
	assert_unpublished(entries, refs, count, next_id);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(next_id, 19);
	ck_assert_uint_eq(entries[0].sre_id, 17);
	ck_assert_uint_eq(entries[1].sre_id, 18);
	ck_assert_uint_eq(refs[1].mode, REFFS_V2_POLICY_SIDECAR);
	fixture_done(&f);
}
END_TEST

START_TEST(test_cold_file_refusals_do_not_publish)
{
	struct fixture f;
	struct sb_registry_entry entries[2];
	struct reffs_v2_registry_policy_ref refs[2];
	uint32_t count = 99, next_id = 99;
	int fd;

	fixture_init(&f);
	memset(entries, 0xa5, sizeof(entries));
	memset(refs, 0xa5, sizeof(refs));
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 -ENOENT);
	assert_unpublished(entries, refs, count, next_id);
	write_registry(&f, f.length - 1);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 -EBADMSG);
	assert_unpublished(entries, refs, count, next_id);
	ck_assert_int_eq(unlinkat(f.dirfd, "superblocks.registry", 0), 0);
	fd = openat(f.dirfd, "superblocks.registry",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(
		ftruncate(fd, REFFS_V2_REGISTRY_HEADER_LEN +
				      REFFS_V2_REGISTRY_SEAL_LEN +
				      (REFFS_V2_REGISTRY_MAX_ENTRIES + 1UL) *
					      (REFFS_V2_REGISTRY_ENTRY_LEN +
					       REFFS_V2_REGISTRY_REF_LEN)),
		0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 -EBADMSG);
	assert_unpublished(entries, refs, count, next_id);
	ck_assert_int_eq(unlinkat(f.dirfd, "superblocks.registry", 0), 0);
	ck_assert_int_eq(mkfifoat(f.dirfd, "superblocks.registry", 0600), 0);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 -EBADMSG);
	assert_unpublished(entries, refs, count, next_id);
	fixture_done(&f);
}
END_TEST

START_TEST(test_synthetic_v1_to_v2_marker_publication)
{
	struct fixture f;
	struct sb_registry_entry entries[2] = { 0 };
	struct reffs_v2_registry_policy_ref refs[2] = { 0 };
	uint8_t old_digest[32];
	uint32_t count = 0, next_id = 0;
	bool replaced = false;

	fixture_init(&f);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	write_v1_registry(&f, old_digest);
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 0);
	ck_assert(replaced);
	ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(next_id, 19);
	ck_assert_uint_eq(entries[1].sre_id, 18);
	ck_assert_int_eq(sb_registry_load(f.path), -EINVAL);
	fixture_done(&f);
}
END_TEST

START_TEST(test_marker_preflight_and_post_replace_uncertainty)
{
	struct fixture f;
	struct sb_registry_entry entries[2] = { 0 };
	struct reffs_v2_registry_policy_ref refs[2] = { 0 };
	uint8_t old_digest[32], wrong_digest[32];
	uint32_t count = 0, next_id = 0;
	bool replaced = true;

	fixture_init(&f);
	publish_policy(&f, 0);
	write_v1_registry(&f, old_digest);
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 -ENOENT);
	ck_assert(!replaced);
	ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	publish_policy(&f, 1);
	memcpy(wrong_digest, old_digest, sizeof(wrong_digest));
	wrong_digest[0] ^= 1;
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", wrong_digest,
				 f.bytes, f.length, &replaced),
			 -EBADMSG);
	ck_assert(!replaced);
	fail_marker_dirsync = true;
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 -EIO);
	fail_marker_dirsync = false;
	ck_assert(replaced);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(next_id, 19);
	fixture_done(&f);
}
END_TEST

START_TEST(test_marker_pre_replace_failures_preserve_v1)
{
	for (unsigned int stage = 0; stage < 2; stage++) {
		struct fixture f;
		uint8_t old_digest[32], actual_digest[32];
		uint8_t old_bytes[sizeof(struct sb_registry_header) +
				  sizeof(f.entries)];
		bool replaced = true;
		int fd;

		fixture_init(&f);
		publish_policy(&f, 0);
		publish_policy(&f, 1);
		write_v1_registry(&f, old_digest);
		fail_marker_filesync = stage == 0;
		fail_marker_replace = stage == 1;
		ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
					 f.dirfd, "registry-stage", old_digest,
					 f.bytes, f.length, &replaced),
				 -EIO);
		fail_marker_filesync = false;
		fail_marker_replace = false;
		ck_assert(!replaced);
		ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0),
				 0);
		fd = openat(f.dirfd, "superblocks.registry",
			    O_RDONLY | O_CLOEXEC);
		ck_assert_int_ge(fd, 0);
		ck_assert_int_eq(read(fd, old_bytes, sizeof(old_bytes)),
				 sizeof(old_bytes));
		ck_assert_int_eq(close(fd), 0);
		ck_assert_ptr_nonnull(
			SHA256(old_bytes, sizeof(old_bytes), actual_digest));
		ck_assert_mem_eq(actual_digest, old_digest, sizeof(old_digest));
		fixture_done(&f);
	}
}
END_TEST

START_TEST(test_marker_post_replace_readback_uncertain)
{
	struct fixture f;
	struct sb_registry_entry entries[2] = { 0 };
	struct reffs_v2_registry_policy_ref refs[2] = { 0 };
	uint8_t old_digest[32];
	uint32_t count = 99, next_id = 99;
	bool replaced = false;

	fixture_init(&f);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	write_v1_registry(&f, old_digest);
	corrupt_marker_final = true;
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 -EBADMSG);
	corrupt_marker_final = false;
	ck_assert(replaced);
	ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(faccessat(f.dirfd, "superblocks.registry", F_OK, 0),
			 0);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_uint_eq(next_id, 99);
	fixture_done(&f);
}
END_TEST

START_TEST(test_marker_native_snapshot_mismatch_refused)
{
	struct fixture f;
	uint8_t old_digest[32];
	bool replaced = true;

	fixture_init(&f);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	f.entries[1].sre_id = 20; /* V1 has a different native entry. */
	write_v1_registry(&f, old_digest);
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 -EBADMSG);
	ck_assert(!replaced);
	ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	fixture_done(&f);
}
END_TEST

START_TEST(test_marker_staged_byte_mismatch_preserves_v1)
{
	struct fixture f;
	uint8_t old_digest[32], actual_digest[32];
	uint8_t old_bytes[sizeof(struct sb_registry_header) + sizeof(f.entries)];
	bool replaced = true;
	int fd;

	fixture_init(&f);
	publish_policy(&f, 0);
	publish_policy(&f, 1);
	write_v1_registry(&f, old_digest);
	corrupt_marker_temp = true;
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 -EBADMSG);
	corrupt_marker_temp = false;
	ck_assert(!replaced);
	ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0), 0);
	fd = openat(f.dirfd, "superblocks.registry", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, old_bytes, sizeof(old_bytes)),
			 sizeof(old_bytes));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_ptr_nonnull(
		SHA256(old_bytes, sizeof(old_bytes), actual_digest));
	ck_assert_mem_eq(actual_digest, old_digest, sizeof(old_digest));
	fixture_done(&f);
}
END_TEST

START_TEST(test_v1_sidecar_policy_stage)
{
	struct fixture f;
	struct reffs_v2_policy_record policy;
	struct reffs_v2_registry_policy_ref ref;
	struct sb_registry_client_rule old = { 0 };
	uint8_t encoded[REFFS_V2_POLICY_MAX_LEN];
	size_t written = 0;

	fixture_init(&f);
	strcpy(old.srcr_match, "*");
	old.srcr_flags = SRCR_RW;
	old.srcr_nflavors = 1;
	old.srcr_flavors[0] = REFFS_AUTH_SYS;
	write_v1_rules(&f, 1, &old);
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 0);
	ck_assert_uint_eq(policy.sb_id, 17);
	ck_assert_uint_eq(policy.count, 1);
	ck_assert_str_eq(policy.rules[0].match, "*");
	ck_assert_uint_eq(policy.rules[0].flags, SRCR_RW);
	ck_assert_uint_eq(ref.mode, REFFS_V2_POLICY_SIDECAR);
	ck_assert_int_eq(reffs_v2_policy_encode(&policy, encoded,
						sizeof(encoded), &written),
			 0);
	ck_assert_uint_eq(ref.sidecar_len, written);
	ck_assert_mem_eq(ref.digest,
			 encoded + written - REFFS_V2_POLICY_SEAL_LEN,
			 REFFS_V2_POLICY_SEAL_LEN);
	fixture_done(&f);
}
END_TEST

START_TEST(test_v1_sidecar_absence_and_refusals)
{
	struct fixture f;
	struct reffs_v2_policy_record policy;
	struct reffs_v2_registry_policy_ref ref;
	struct sb_registry_client_rule old = { 0 };

	fixture_init(&f);
	memset(&policy, 0xa5, sizeof(policy));
	memset(&ref, 0xa5, sizeof(ref));
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 -ENODATA);
	assert_policy_unpublished(&policy, &ref);
	f.entries[0].sre_nflavors = 0;
	f.entries[0].sre_flavors[0] = 0;
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 0);
	ck_assert_uint_eq(ref.mode, REFFS_V2_POLICY_EMPTY);
	ck_assert_uint_eq(policy.count, 0);
	f.entries[0].sre_nflavors = 1;
	f.entries[0].sre_flavors[0] = REFFS_AUTH_SYS;
	memset(&policy, 0xa5, sizeof(policy));
	memset(&ref, 0xa5, sizeof(ref));
	strcpy(old.srcr_match, "*");
	old.srcr_nflavors = 1;
	old.srcr_flavors[0] = REFFS_AUTH_SYS;
	write_v1_rules(&f, 2, &old); /* Count exceeds exact file payload. */
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 -EBADMSG);
	assert_policy_unpublished(&policy, &ref);
	ck_assert_int_eq(unlinkat(f.dirfd, "sb_17.clients", 0), 0);
	old.srcr_flags = 0x80000000U;
	write_v1_rules(&f, 1, &old);
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 -EBADMSG);
	assert_policy_unpublished(&policy, &ref);
	ck_assert_int_eq(unlinkat(f.dirfd, "sb_17.clients", 0), 0);
	old.srcr_flags = SRCR_RW;
	old.srcr_flavors[0] = REFFS_AUTH_KRB5;
	write_v1_rules(&f, 1, &old);
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 -EBADMSG);
	assert_policy_unpublished(&policy, &ref);
	fixture_done(&f);
}
END_TEST

START_TEST(test_complete_synthetic_v1_policy_transition)
{
	struct fixture f;
	struct sb_registry_entry entries[2] = { 0 };
	struct reffs_v2_registry_policy_ref refs[2] = { 0 };
	struct sb_registry_client_rule old = { 0 };
	uint8_t old_digest[32];
	uint8_t preserved[TWO_BYTES];
	uint32_t count = 0, next_id = 0;
	bool replaced = false, linked;
	int fd;

	fixture_init(&f);
	strcpy(old.srcr_match, "*");
	old.srcr_nflavors = 1;
	old.srcr_flavors[0] = REFFS_AUTH_SYS;
	write_v1_rules_for(&f, 17, 1, &old);
	write_v1_rules_for(&f, 18, 1, &old);
	write_v1_registry(&f, old_digest);
	for (unsigned int i = 0; i < 2; i++) {
		ck_assert_int_eq(
			reffs_v1_policy_stage_at(f.dirfd, &f.entries[i],
						 f.policies[i].generation_id,
						 &f.policies[i], &f.refs[i]),
			0);
		linked = false;
		ck_assert_int_eq(reffs_v2_policy_publish_at(
					 f.dirfd, i ? "stage-b" : "stage-a",
					 &f.policies[i], &linked),
				 0);
		ck_assert(linked);
	}
	ck_assert_int_eq(reffs_v2_registry_encode(f.entries, f.refs, 2, 19,
						  f.bytes, sizeof(f.bytes),
						  &f.length),
			 0);
	ck_assert_int_eq(reffs_v2_registry_publish_fixture_at(
				 f.dirfd, "registry-stage", old_digest, f.bytes,
				 f.length, &replaced),
			 0);
	ck_assert(replaced);
	ck_assert_int_eq(reffs_v2_registry_read_join_at(f.dirfd, entries, refs,
							2, &count, &next_id),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(next_id, 19);
	ck_assert_mem_eq(refs[0].digest, f.refs[0].digest,
			 sizeof(refs[0].digest));
	ck_assert_mem_eq(refs[1].digest, f.refs[1].digest,
			 sizeof(refs[1].digest));
	ck_assert_int_eq(sb_registry_load(f.path), -EINVAL);
	ck_assert_int_eq(sb_registry_save(f.path), -EINVAL);
	ck_assert_uint_eq(sb_registry_alloc_id(f.path), 0);
	fd = openat(f.dirfd, "superblocks.registry", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, preserved, f.length), f.length);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_mem_eq(preserved, f.bytes, f.length);
	fixture_done(&f);
}
END_TEST

START_TEST(test_incomplete_v1_policy_stops_before_marker)
{
	struct fixture f;
	struct sb_registry_client_rule old = { 0 };
	struct reffs_v2_policy_record policy;
	struct reffs_v2_registry_policy_ref ref;
	uint8_t old_digest[32], actual_digest[32];
	uint8_t bytes[sizeof(struct sb_registry_header) + sizeof(f.entries)];
	int fd;

	fixture_init(&f);
	strcpy(old.srcr_match, "*");
	old.srcr_nflavors = 1;
	old.srcr_flavors[0] = REFFS_AUTH_SYS;
	write_v1_rules_for(&f, 17, 1, &old);
	write_v1_registry(&f, old_digest);
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[0],
						  f.policies[0].generation_id,
						  &policy, &ref),
			 0);
	ck_assert_int_eq(reffs_v1_policy_stage_at(f.dirfd, &f.entries[1],
						  f.policies[1].generation_id,
						  &policy, &ref),
			 -ENODATA);
	fd = openat(f.dirfd, "superblocks.registry", O_RDONLY | O_CLOEXEC);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(read(fd, bytes, sizeof(bytes)), sizeof(bytes));
	ck_assert_int_eq(close(fd), 0);
	ck_assert_ptr_nonnull(SHA256(bytes, sizeof(bytes), actual_digest));
	ck_assert_mem_eq(actual_digest, old_digest, sizeof(old_digest));
	ck_assert_int_eq(faccessat(f.dirfd, "registry-stage", F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	fixture_done(&f);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v2_registry_codec");
	TCase *tc = tcase_create("offline cold join");
	SRunner *runner;
	int failures;

	tcase_add_test(tc, test_full_join_and_old_reader_refusal);
	tcase_add_test(tc, test_all_sidecars_required_before_publication);
	tcase_add_test(tc, test_format_and_reference_refusal);
	tcase_add_test(tc, test_empty_policy_needs_no_sidecar);
	tcase_add_test(tc, test_independent_empty_registry_vector);
	tcase_add_test(tc, test_independent_nonempty_registry_vector);
	tcase_add_test(tc, test_cold_file_read_and_full_join);
	tcase_add_test(tc, test_cold_file_refusals_do_not_publish);
	tcase_add_test(tc, test_synthetic_v1_to_v2_marker_publication);
	tcase_add_test(tc, test_marker_preflight_and_post_replace_uncertainty);
	tcase_add_test(tc, test_marker_pre_replace_failures_preserve_v1);
	tcase_add_test(tc, test_marker_post_replace_readback_uncertain);
	tcase_add_test(tc, test_marker_native_snapshot_mismatch_refused);
	tcase_add_test(tc, test_marker_staged_byte_mismatch_preserves_v1);
	tcase_add_test(tc, test_v1_sidecar_policy_stage);
	tcase_add_test(tc, test_v1_sidecar_absence_and_refusals);
	tcase_add_test(tc, test_complete_synthetic_v1_policy_transition);
	tcase_add_test(tc, test_incomplete_v1_policy_stops_before_marker);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
