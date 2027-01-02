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

#include "nfs4/v4_generation_codec.h"
#include "nfs4/v4_generation_join.h"
#include "nfs4/v4_cold_select.h"
#include "nfs4/v4_cold_file.h"
#include "reffs/v4_manifest_codec.h"
#include "reffs/v4_inode_io.h"

static bool fail_generation_file_sync;
static bool fail_generation_directory_sync;
static bool fail_slot_file_sync;
static bool fail_slot_directory_sync;

int reffs_v4_generation_sync_file(int fd)
{
	if (fail_generation_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_generation_sync_directory(int dirfd)
{
	if (fail_generation_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_slot_sync_file(int fd)
{
	if (fail_slot_file_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(fd);
}

int reffs_v4_slot_sync_directory(int dirfd)
{
	if (fail_slot_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

/* Independently encoded by the Python V4 model: CRC32C, payload aabbcc. */
static const char literal_hex[] =
	"4646563247454e340000000400000001000000840102030405060708090a0b0c"
	"0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c"
	"2d2e2f3000000000000000110000000000000000000000000000000799aabbcd"
	"ddeeff000102030405060708000000090000000a0000000b0000000300000002"
	"00000004fe1be980aabbcca49620171f7faacf277aa8a8ada8a63497551af63b"
	"de39cbfa22e7d367a8f164";

/* Independently packed manifest fixture; the selected object digest is
 * inserted and the manifest resealed before decoding. */
static const char manifest_hex[] =
	"464656324d4e46340000000400000001000000600102030405060708090a0b0c0d0e0f"
	"101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f30"
	"000000000000001100000000000000020000000000001000000000010000000000000000"
	"00000000000000070102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
	"00000000000000000000000000000000000000000000000000000000000000000000000000"
	"00000000000000000000000000000000000000000000000000000000000000000000000000"
	"000000000000"
	"7319017a75a715e14656222051eb9d516f1851e99935726575b60bc3dd1e9e53";

static uint8_t hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return (uint8_t)(c - '0');
	return (uint8_t)(c - 'a' + 10);
}

static void literal(uint8_t out[171])
{
	ck_assert_uint_eq(strlen(literal_hex), 342);
	for (size_t i = 0; i < 171; i++)
		out[i] = (hex_nibble(literal_hex[2 * i]) << 4) |
			 hex_nibble(literal_hex[2 * i + 1]);
}

static void reseal(uint8_t *bytes, size_t length);

static void matching_manifest_bytes(const uint8_t *object, size_t object_length,
				    uint8_t bytes[256])
{
	ck_assert_uint_eq(strlen(manifest_hex), 512);
	for (size_t i = 0; i < 256; i++)
		bytes[i] = (hex_nibble(manifest_hex[2 * i]) << 4) |
			   hex_nibble(manifest_hex[2 * i + 1]);
	ck_assert_ptr_nonnull(SHA256(object, object_length, bytes + 112));
	reseal(bytes, 256);
}

static struct reffs_v4_manifest *matching_manifest(const uint8_t *object,
						   size_t object_length)
{
	uint8_t bytes[256];
	struct reffs_v4_manifest *manifest = NULL;

	matching_manifest_bytes(object, object_length, bytes);
	ck_assert_int_eq(
		reffs_v4_manifest_decode(bytes, sizeof(bytes), &manifest), 0);
	return manifest;
}

static void reseal(uint8_t *bytes, size_t length)
{
	ck_assert_ptr_nonnull(SHA256(bytes, length - SHA256_DIGEST_LENGTH,
				     bytes + length - SHA256_DIGEST_LENGTH));
}

static void refuse_unchanged(const uint8_t *bytes, size_t length)
{
	struct reffs_v4_generation out = { .inode_no = 99,
					   .payload = (const uint8_t *)0x1 };

	ck_assert_int_ne(reffs_v4_generation_decode(bytes, length, &out), 0);
	ck_assert_uint_eq(out.inode_no, 99);
	ck_assert_ptr_eq(out.payload, (const uint8_t *)0x1);
}

START_TEST(test_independent_crc32c_object)
{
	uint8_t bytes[171];
	struct reffs_v4_generation out = { 0 };

	literal(bytes);
	ck_assert_int_eq(reffs_v4_generation_decode(bytes, sizeof(bytes), &out),
			 0);
	ck_assert_uint_eq(out.store_id[0], 1);
	ck_assert_uint_eq(out.super_id[15], 32);
	ck_assert_uint_eq(out.file_id[15], 48);
	ck_assert_uint_eq(out.inode_no, 17);
	ck_assert_uint_eq(out.index, 0);
	ck_assert_uint_eq(out.generation_id, 7);
	ck_assert_uint_eq(out.guard_gen, 0x99aabbcd);
	ck_assert_uint_eq(out.guard_client, 0xddeeff00);
	ck_assert_uint_eq(out.owner_cohort, UINT64_C(0x0102030405060708));
	ck_assert_uint_eq(out.owner_id, 10);
	ck_assert_uint_eq(out.algorithm, 2);
	ck_assert_uint_eq(out.checksum_len, 4);
	ck_assert_uint_eq(out.payload_len, 3);
	ck_assert_int_eq(memcmp(out.checksum, "\xfe\x1b\xe9\x80", 4), 0);
	ck_assert_ptr_eq(out.payload, bytes + 136);
	ck_assert_int_eq(memcmp(out.payload, "\xaa\xbb\xcc", 3), 0);
}
END_TEST

static void encode_refuses_unchanged(const struct reffs_v4_generation *record,
				     size_t capacity, int expected)
{
	uint8_t bytes[171];
	size_t length = 77;

	memset(bytes, 0xa5, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_generation_encode(record, bytes, capacity,
						    &length),
			 expected);
	ck_assert_uint_eq(length, 77);
	for (size_t i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
}

START_TEST(test_encode_matches_independent_object)
{
	uint8_t original[171], encoded[171];
	struct reffs_v4_generation record;
	size_t length = 0;

	literal(original);
	ck_assert_int_eq(reffs_v4_generation_decode(original, sizeof(original),
						    &record),
			 0);
	ck_assert_int_eq(reffs_v4_generation_encode(&record, encoded,
						    sizeof(encoded), &length),
			 0);
	ck_assert_uint_eq(length, sizeof(original));
	ck_assert_mem_eq(encoded, original, length);
	encode_refuses_unchanged(&record, sizeof(encoded) - 1, -ENOSPC);
	record.guard_gen++;
	encode_refuses_unchanged(&record, sizeof(encoded), -EBADMSG);
	record.guard_gen--;
	record.checksum[0] ^= 1;
	encode_refuses_unchanged(&record, sizeof(encoded), -EBADMSG);
	record.checksum[0] ^= 1;
	record.payload_len = 0;
	encode_refuses_unchanged(&record, sizeof(encoded), -EINVAL);
	record.payload_len = 3;
	memset(record.file_id, 0, sizeof(record.file_id));
	encode_refuses_unchanged(&record, sizeof(encoded), -EINVAL);

	literal(original);
	original[127] = 0; /* CHECKSUM_ALG_NONE keeps only the object seal. */
	original[131] = 0;
	memmove(original + 132, original + 136, 3);
	reseal(original, 167);
	ck_assert_int_eq(reffs_v4_generation_decode(original, 167, &record), 0);
	ck_assert_int_eq(reffs_v4_generation_encode(&record, encoded,
						    sizeof(encoded), &length),
			 0);
	ck_assert_uint_eq(length, 167);
	ck_assert_mem_eq(encoded, original, length);
}
END_TEST

START_TEST(test_length_identity_and_seal_refusals)
{
	uint8_t bytes[172];

	literal(bytes);
	refuse_unchanged(bytes, 170);
	refuse_unchanged(bytes, 172);
	bytes[8] = 1; /* unsupported version, even after resealing */
	reseal(bytes, 171);
	refuse_unchanged(bytes, 171);
	literal(bytes);
	memset(bytes + 52, 0, 16);
	reseal(bytes, 171);
	refuse_unchanged(bytes, 171);
	literal(bytes);
	bytes[136] ^= 1;
	refuse_unchanged(bytes, 171);
}
END_TEST

START_TEST(test_canonical_checksum_and_algorithm_refusals)
{
	uint8_t bytes[171];

	literal(bytes);
	bytes[132] ^= 1; /* valid object seal does not rescue wrong checksum */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
	literal(bytes);
	bytes[127] = 6; /* not implemented by this experimental model */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
	literal(bytes);
	bytes[131] = 5; /* inconsistent registered value length */
	reseal(bytes, sizeof(bytes));
	refuse_unchanged(bytes, sizeof(bytes));
}
END_TEST

START_TEST(test_none_retains_sealed_payload)
{
	uint8_t bytes[171];
	struct reffs_v4_generation out = { 0 };

	literal(bytes);
	/* NONE has no protocol digest; the object seal still covers payload. */
	bytes[127] = 0;
	bytes[131] = 0;
	memmove(bytes + 132, bytes + 136, 3);
	reseal(bytes, 167);
	ck_assert_int_eq(reffs_v4_generation_decode(bytes, 167, &out), 0);
	ck_assert_uint_eq(out.checksum_len, 0);
	ck_assert_uint_eq(out.payload_len, 3);
	ck_assert_ptr_eq(out.payload, bytes + 132);
	ck_assert_int_eq(memcmp(out.payload, "\xaa\xbb\xcc", 3), 0);
}
END_TEST

static void join_refuse_unchanged(struct reffs_v4_manifest *manifest,
				  uint64_t index,
				  enum reffs_v4_generation_role role,
				  const uint8_t *object, size_t length)
{
	struct reffs_v4_generation out = { .inode_no = 99,
					   .payload = (const uint8_t *)0x1 };

	ck_assert_int_ne(reffs_v4_generation_join(manifest, index, role, object,
						  length, &out),
			 0);
	ck_assert_uint_eq(out.inode_no, 99);
	ck_assert_ptr_eq(out.payload, (const uint8_t *)0x1);
}

START_TEST(test_manifest_object_join)
{
	uint8_t object[171];
	struct reffs_v4_manifest *manifest;
	struct reffs_v4_generation out = { 0 };

	literal(object);
	manifest = matching_manifest(object, sizeof(object));
	ck_assert_int_eq(reffs_v4_generation_join(manifest, 0,
						  REFFS_V4_COMMITTED, object,
						  sizeof(object), &out),
			 0);
	ck_assert_uint_eq(out.generation_id, 7);
	ck_assert_ptr_eq(out.payload, object + 136);
	reffs_v4_manifest_free(manifest);
}
END_TEST

START_TEST(test_join_rejects_wrong_reference_and_missing_role)
{
	uint8_t object[171];
	struct reffs_v4_manifest *manifest;

	literal(object);
	manifest = matching_manifest(object, sizeof(object));
	join_refuse_unchanged(manifest, 1, REFFS_V4_COMMITTED, object,
			      sizeof(object));
	join_refuse_unchanged(manifest, 0, REFFS_V4_PRIVATE, object,
			      sizeof(object));
	manifest->entries[0].committed.generation_id++;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object,
			      sizeof(object));
	manifest->entries[0].committed.generation_id--;
	manifest->entries[0].index = 1;
	join_refuse_unchanged(manifest, 1, REFFS_V4_COMMITTED, object,
			      sizeof(object));
	manifest->entries[0].index = 0;
	manifest->entries[0].committed.digest[0] ^= 1;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object,
			      sizeof(object));
	reffs_v4_manifest_free(manifest);
}
END_TEST

START_TEST(test_join_rejects_all_parent_identity_mismatches)
{
	uint8_t object[171];
	struct reffs_v4_manifest *manifest;

	literal(object);
	manifest = matching_manifest(object, sizeof(object));
	manifest->store_id[0] ^= 1;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 171);
	manifest->store_id[0] ^= 1;
	manifest->super_id[0] ^= 1;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 171);
	manifest->super_id[0] ^= 1;
	manifest->file_id[0] ^= 1;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 171);
	manifest->file_id[0] ^= 1;
	manifest->inode_no++;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 171);
	reffs_v4_manifest_free(manifest);
}
END_TEST

START_TEST(test_join_requires_valid_full_object)
{
	uint8_t object[171];
	struct reffs_v4_manifest *manifest;

	literal(object);
	manifest = matching_manifest(object, sizeof(object));
	object[136] ^= 1;
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 171);
	reseal(object, 171); /* valid seal, but wrong stored checksum/digest */
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 171);
	reffs_v4_manifest_free(manifest);
	literal(object);
	object[127] = 0; /* NONE has no stored checksum */
	object[131] = 0;
	memmove(object + 132, object + 136, 3);
	reseal(object, 167);
	manifest = matching_manifest(object, 167);
	object[132] ^= 1;
	reseal(object, 167);
	join_refuse_unchanged(manifest, 0, REFFS_V4_COMMITTED, object, 167);
	reffs_v4_manifest_free(manifest);
}
END_TEST

static void select_refuse_unchanged(const struct reffs_v4_cold_slot slots[2],
				    const struct reffs_v4_cold_object *objects,
				    size_t count)
{
	struct reffs_v4_manifest *result = (void *)0x1;
	unsigned int selected = 99;

	ck_assert_int_ne(reffs_v4_cold_select(slots, objects, count, &result,
					      &selected),
			 0);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
}

START_TEST(test_cold_select_one_and_two_valid_slots)
{
	uint8_t object[171], first[256], second[256];
	struct reffs_v4_cold_object objects[1];
	struct reffs_v4_cold_slot slots[2];
	struct reffs_v4_manifest *result = NULL;
	unsigned int selected = 99;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	memcpy(second, first, sizeof(second));
	objects[0] =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	ck_assert_int_eq(
		reffs_v4_cold_select(slots, objects, 1, &result, &selected), 0);
	ck_assert_uint_eq(selected, 0);
	ck_assert_uint_eq(result->sequence, 2);
	reffs_v4_manifest_free(result);
	result = NULL;
	slots[1] = (struct reffs_v4_cold_slot){ second, sizeof(second) };
	ck_assert_int_eq(
		reffs_v4_cold_select(slots, objects, 1, &result, &selected), 0);
	ck_assert_uint_eq(selected, 0); /* identical equal-sequence slots */
	reffs_v4_manifest_free(result);
	result = NULL;
	second[83] = 3; /* higher sequence, same complete reference */
	reseal(second, sizeof(second));
	ck_assert_int_eq(
		reffs_v4_cold_select(slots, objects, 1, &result, &selected), 0);
	ck_assert_uint_eq(selected, 1);
	ck_assert_uint_eq(result->sequence, 3);
	reffs_v4_manifest_free(result);
	result = NULL;
	slots[0] = (struct reffs_v4_cold_slot){ NULL, 0 };
	ck_assert_int_eq(
		reffs_v4_cold_select(slots, objects, 1, &result, &selected), 0);
	ck_assert_uint_eq(selected, 1);
	reffs_v4_manifest_free(result);
}
END_TEST

START_TEST(test_cold_select_refuses_incomplete_or_invalid_present_slot)
{
	uint8_t object[171], first[256], second[256];
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	memcpy(second, first, sizeof(second));
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ second, sizeof(second) };
	second[255] ^= 1; /* invalid lower/equal slot is not skipped */
	select_refuse_unchanged(slots, &object_ref, 1);
	memcpy(second, first, sizeof(second));
	second[83] = 3;
	second[111] = 8; /* higher slot points to absent generation */
	reseal(second, sizeof(second));
	select_refuse_unchanged(slots, &object_ref, 1);
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 1 };
	select_refuse_unchanged(slots, &object_ref, 1);
}
END_TEST

START_TEST(test_cold_select_refuses_conflicting_slots)
{
	uint8_t object[171], first[256], second[256];
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	memcpy(second, first, sizeof(second));
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ second, sizeof(second) };
	second[91] = 1; /* same sequence, different valid high-water */
	reseal(second, sizeof(second));
	select_refuse_unchanged(slots, &object_ref, 1);
	memcpy(second, first, sizeof(second));
	second[95] = 0; /* no references in second slot */
	second[52] ^= 1; /* different file identity */
	reseal(second, 128);
	slots[1].length = 128;
	select_refuse_unchanged(slots, &object_ref, 1);
}
END_TEST

START_TEST(test_cold_select_requires_unique_object_keys)
{
	uint8_t object[171], first[256];
	struct reffs_v4_cold_object objects[2];
	struct reffs_v4_cold_slot slots[2];

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	objects[0] =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	objects[1] = objects[0];
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	select_refuse_unchanged(slots, objects, 2);
	objects[1].generation_id = 6; /* descending object list */
	select_refuse_unchanged(slots, objects, 2);
}
END_TEST

START_TEST(test_cold_select_checks_private_and_predecessor_refs)
{
	uint8_t object[171], first[256];
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];
	struct reffs_v4_manifest *result = NULL;
	unsigned int selected = 99;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	memcpy(first + 144, first + 104, 40); /* private */
	memcpy(first + 184, first + 104, 40); /* predecessor */
	reseal(first, sizeof(first));
	ck_assert_int_eq(reffs_v4_cold_select(slots, &object_ref, 1, &result,
					      &selected),
			 0);
	reffs_v4_manifest_free(result);
	first[152] ^= 1; /* private digest */
	reseal(first, sizeof(first));
	select_refuse_unchanged(slots, &object_ref, 1);
	first[152] ^= 1;
	first[191] = 8; /* missing predecessor generation */
	reseal(first, sizeof(first));
	select_refuse_unchanged(slots, &object_ref, 1);
}
END_TEST

static struct reffs_v4_inode_record decoded_inode(void)
{
	struct reffs_v4_inode_record input = { 0 }, output = { 0 };
	uint8_t bytes[REFFS_V4_INODE_MAX_LEN];
	size_t written = 0;

	for (unsigned int i = 0; i < 16; i++) {
		input.store_id[i] = (uint8_t)(i + 1);
		input.super_id[i] = (uint8_t)(i + 17);
		input.file_id[i] = (uint8_t)(i + 33);
	}
	input.inode_no = 17;
	input.revision = 1;
	input.phase = REFFS_V4_INODE_ENABLED;
	input.metadata.nlink = 1;
	input.metadata.mode = S_IFREG | 0644;
	input.metadata.size = 3;
	ck_assert_int_eq(reffs_v4_inode_encode(&input, bytes, sizeof(bytes),
					       &written),
			 0);
	ck_assert_int_eq(reffs_v4_inode_decode(bytes, written, &output), 0);
	return output;
}

START_TEST(test_cold_file_format_selection)
{
	uint8_t object[171], manifest[256], conflicting[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2] = { 0 };
	struct reffs_v4_file_selection selected = {
		.format = REFFS_V4_FILE_ENABLED,
		.manifest = (void *)0x1,
		.selected_slot = 99,
	};
	int ret;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	ret = reffs_v4_file_format_select_offline(true, NULL, true, true, slots,
						  NULL, 0, &selected);
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(selected.format, REFFS_V4_FILE_LEGACY);
	ck_assert_ptr_null(selected.manifest);
	ck_assert_uint_eq(selected.selected_slot, 0);

	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	selected.manifest = (void *)0x1;
	selected.selected_slot = 99;
	ret = reffs_v4_file_format_select_offline(true, NULL, true, false,
						  slots, NULL, 0, &selected);
	ck_assert_int_eq(ret, -EBADMSG);
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	ck_assert_uint_eq(selected.selected_slot, 99);

	inode.phase = REFFS_V4_INODE_PREPARING;
	ret = reffs_v4_file_format_select_offline(
		false, &inode, false, false, slots, &object_ref, 1, &selected);
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(selected.format, REFFS_V4_FILE_PREPARING);
	ck_assert_ptr_null(selected.manifest);
	ck_assert_uint_eq(selected.selected_slot, 0);
	/* PREPARING remains nonadmitting even with no root yet. */
	slots[0] = (struct reffs_v4_cold_slot){ NULL, 0 };
	ret = reffs_v4_file_format_select_offline(false, &inode, false, false,
						  slots, NULL, 0, &selected);
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(selected.format, REFFS_V4_FILE_PREPARING);
	ret = reffs_v4_file_format_select_offline(false, &inode, true, false,
						  slots, NULL, 0, &selected);
	ck_assert_int_eq(ret, -EBADMSG);
	ck_assert_int_eq(selected.format, REFFS_V4_FILE_PREPARING);

	inode.phase = REFFS_V4_INODE_ENABLED;
	selected.manifest = (void *)0x1;
	selected.selected_slot = 99;
	ret = reffs_v4_file_format_select_offline(false, &inode, false, true,
						  slots, NULL, 0, &selected);
	ck_assert_int_eq(ret, -EBADMSG);
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	ret = reffs_v4_file_format_select_offline(false, &inode, false, false,
						  slots, NULL, 0, &selected);
	ck_assert_int_eq(ret, -ENOENT);
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	ck_assert_uint_eq(selected.selected_slot, 99);
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	inode.file_id[0] ^= 1;
	ret = reffs_v4_file_format_select_offline(
		false, &inode, false, false, slots, &object_ref, 1, &selected);
	ck_assert_int_eq(ret, -EBADMSG);
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	inode.file_id[0] ^= 1;
	memcpy(conflicting, manifest, sizeof(conflicting));
	conflicting[10] ^= 1; /* damage the second slot's sealed header */
	slots[1] =
		(struct reffs_v4_cold_slot){ conflicting, sizeof(conflicting) };
	ret = reffs_v4_file_format_select_offline(
		false, &inode, false, false, slots, &object_ref, 1, &selected);
	ck_assert_int_ne(ret, 0);
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	memcpy(conflicting, manifest, sizeof(conflicting));
	conflicting[91] = 1; /* valid equal-sequence, divergent high-water */
	reseal(conflicting, sizeof(conflicting));
	ret = reffs_v4_file_format_select_offline(
		false, &inode, false, false, slots, &object_ref, 1, &selected);
	ck_assert_int_eq(ret, -EBADMSG);
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	ret = reffs_v4_file_format_select_offline(false, &inode, false, false,
						  slots, NULL, 0, &selected);
	ck_assert_int_ne(ret, 0); /* missing referenced generation */
	ck_assert_ptr_eq(selected.manifest, (void *)0x1);
	ret = reffs_v4_file_format_select_offline(
		false, &inode, false, false, slots, &object_ref, 1, &selected);
	ck_assert_int_eq(ret, 0);
	ck_assert_int_eq(selected.format, REFFS_V4_FILE_ENABLED);
	ck_assert_ptr_nonnull(selected.manifest);
	ck_assert_uint_eq(selected.selected_slot, 0);
	reffs_v4_manifest_free(selected.manifest);
}
END_TEST

static void
inode_join_refuse_unchanged(const struct reffs_v4_inode_record *inode,
			    const struct reffs_v4_cold_slot slots[2],
			    const struct reffs_v4_cold_object *objects,
			    size_t count)
{
	struct reffs_v4_manifest *result = (void *)0x1;
	unsigned int slot = 99;

	ck_assert_int_ne(reffs_v4_cold_inode_join(inode, slots, objects, count,
						  &result, &slot),
			 0);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(slot, 99);
}

START_TEST(test_cold_inode_enabled_exact_root)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];
	struct reffs_v4_manifest *result = NULL;
	unsigned int slot = 99;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	ck_assert_int_eq(reffs_v4_cold_inode_join(&inode, slots, &object_ref, 1,
						  &result, &slot),
			 0);
	ck_assert_uint_eq(slot, 0);
	ck_assert_uint_eq(result->inode_no, inode.inode_no);
	reffs_v4_manifest_free(result);
}
END_TEST

START_TEST(test_cold_inode_none_generation_uses_internal_integrity)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];
	struct reffs_v4_manifest *result = NULL;
	unsigned int slot = 99;

	literal(object);
	object[127] = 0; /* CHECKSUM_ALG_NONE */
	object[131] = 0; /* zero protocol checksum bytes */
	memmove(object + 132, object + 136, 3);
	reseal(object, 167);
	matching_manifest_bytes(object, 167, manifest);
	object_ref = (struct reffs_v4_cold_object){ 0, 7, object, 167 };
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	ck_assert_int_eq(reffs_v4_cold_inode_join(&inode, slots, &object_ref, 1,
						  &result, &slot),
			 0);
	ck_assert_uint_eq(slot, 0);
	reffs_v4_manifest_free(result);
	object[166] ^= 1; /* damaged object seal still refuses */
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
}
END_TEST

START_TEST(test_cold_inode_preparing_never_selects)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	inode.phase = REFFS_V4_INODE_PREPARING;
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
	slots[0] = (struct reffs_v4_cold_slot){ NULL, 0 };
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
}
END_TEST

START_TEST(test_cold_inode_all_identity_components_required)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	inode.store_id[0] ^= 1;
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
	inode.store_id[0] ^= 1;
	inode.super_id[0] ^= 1;
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
	inode.super_id[0] ^= 1;
	inode.file_id[0] ^= 1;
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
	inode.file_id[0] ^= 1;
	inode.inode_no++;
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
}
END_TEST

START_TEST(test_cold_inode_enabled_requires_complete_root)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_object object_ref;
	struct reffs_v4_cold_slot slots[2];

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	object_ref =
		(struct reffs_v4_cold_object){ 0, 7, object, sizeof(object) };
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	inode_join_refuse_unchanged(&inode, slots, NULL, 0);
	manifest[255] ^= 1;
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
	slots[0] = (struct reffs_v4_cold_slot){ NULL, 0 };
	inode_join_refuse_unchanged(&inode, slots, &object_ref, 1);
}
END_TEST

struct stream_fixture {
	const uint8_t *object;
	size_t length;
	uint8_t expected_digest[SHA256_DIGEST_LENGTH];
	unsigned int fetches;
	unsigned int releases;
	unsigned int active;
	unsigned int peak;
	bool missing;
};

static int stream_fetch(void *context, uint64_t index, uint64_t generation_id,
			const uint8_t digest[32], const uint8_t **bytes,
			size_t *length)
{
	struct stream_fixture *fixture = context;

	ck_assert_uint_eq(index, 0);
	ck_assert_uint_eq(generation_id, 7);
	ck_assert_int_eq(memcmp(digest, fixture->expected_digest,
				sizeof(fixture->expected_digest)),
			 0);
	ck_assert_uint_eq(fixture->active, 0);
	fixture->fetches++;
	if (fixture->missing)
		return -ENOENT;
	fixture->active++;
	if (fixture->active > fixture->peak)
		fixture->peak = fixture->active;
	*bytes = fixture->object;
	*length = fixture->length;
	return 0;
}

static void stream_release(void *context, const uint8_t *bytes, size_t length)
{
	struct stream_fixture *fixture = context;

	ck_assert_ptr_eq(bytes, fixture->object);
	ck_assert_uint_eq(length, fixture->length);
	ck_assert_uint_eq(fixture->active, 1);
	fixture->releases++;
	fixture->active--;
}

static void stream_refuse_unchanged(const struct reffs_v4_cold_slot slots[2],
				    struct stream_fixture *fixture)
{
	struct reffs_v4_manifest *result = (void *)0x1;
	unsigned int selected = 99;

	ck_assert_int_ne(
		reffs_v4_cold_select_stream(slots, fixture, stream_fetch,
					    stream_release, &result, &selected),
		0);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_uint_eq(fixture->active, 0);
}

START_TEST(test_cold_stream_bounds_live_object_and_selects)
{
	uint8_t object[171], first[256], second[256];
	struct reffs_v4_cold_slot slots[2];
	struct stream_fixture fixture = { 0 };
	struct reffs_v4_manifest *result = NULL;
	unsigned int selected = 99;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	memcpy(second, first, sizeof(second));
	second[83] = 3;
	reseal(second, sizeof(second));
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ second, sizeof(second) };
	fixture.object = object;
	fixture.length = sizeof(object);
	ck_assert_ptr_nonnull(
		SHA256(object, sizeof(object), fixture.expected_digest));
	ck_assert_int_eq(
		reffs_v4_cold_select_stream(slots, &fixture, stream_fetch,
					    stream_release, &result, &selected),
		0);
	ck_assert_uint_eq(selected, 1);
	ck_assert_uint_eq(result->sequence, 3);
	ck_assert_uint_eq(fixture.fetches, 2);
	ck_assert_uint_eq(fixture.releases, 2);
	ck_assert_uint_eq(fixture.active, 0);
	ck_assert_uint_eq(fixture.peak, 1);
	reffs_v4_manifest_free(result);
}
END_TEST

START_TEST(test_cold_stream_release_on_refusal)
{
	uint8_t object[171], first[256], second[256];
	struct reffs_v4_cold_slot slots[2];
	struct stream_fixture fixture = { 0 };

	literal(object);
	matching_manifest_bytes(object, sizeof(object), first);
	memcpy(second, first, sizeof(second));
	slots[0] = (struct reffs_v4_cold_slot){ first, sizeof(first) };
	slots[1] = (struct reffs_v4_cold_slot){ second, sizeof(second) };
	fixture.object = object;
	fixture.length = sizeof(object);
	ck_assert_ptr_nonnull(
		SHA256(object, sizeof(object), fixture.expected_digest));
	second[255] ^= 1; /* first object released before second slot fails */
	stream_refuse_unchanged(slots, &fixture);
	ck_assert_uint_eq(fixture.fetches, 1);
	ck_assert_uint_eq(fixture.releases, 1);
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	object[136] ^= 1; /* fetched malformed object is still released */
	stream_refuse_unchanged(slots, &fixture);
	ck_assert_uint_eq(fixture.fetches, 2);
	ck_assert_uint_eq(fixture.releases, 2);
	fixture.missing = true;
	stream_refuse_unchanged(slots, &fixture);
	ck_assert_uint_eq(fixture.fetches, 3);
	ck_assert_uint_eq(fixture.releases, 2); /* failed fetch owns itself */
}
END_TEST

START_TEST(test_cold_inode_stream_phase_and_identity)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_slot slots[2];
	struct stream_fixture fixture = { 0 };
	struct reffs_v4_manifest *result = (void *)0x1;
	unsigned int selected = 99;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	fixture.object = object;
	fixture.length = sizeof(object);
	ck_assert_ptr_nonnull(
		SHA256(object, sizeof(object), fixture.expected_digest));
	inode.phase = REFFS_V4_INODE_PREPARING;
	ck_assert_int_ne(reffs_v4_cold_inode_join_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 0);
	ck_assert_uint_eq(fixture.fetches, 0);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	inode.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_cold_inode_join_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 0);
	ck_assert_uint_eq(fixture.fetches, 1);
	ck_assert_uint_eq(fixture.releases, 1);
	ck_assert_uint_eq(selected, 0);
	reffs_v4_manifest_free(result);
	result = (void *)0x1;
	selected = 99;
	inode.file_id[0] ^= 1;
	ck_assert_int_ne(reffs_v4_cold_inode_join_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 0);
	ck_assert_uint_eq(fixture.fetches, 2);
	ck_assert_uint_eq(fixture.releases, 2);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
}
END_TEST

START_TEST(test_cold_preparing_stream_validates_without_admission)
{
	uint8_t object[171], manifest[256];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_slot slots[2];
	struct stream_fixture fixture = { 0 };
	struct reffs_v4_manifest *result = (void *)0x1;
	unsigned int selected = 99;

	literal(object);
	matching_manifest_bytes(object, sizeof(object), manifest);
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	fixture.object = object;
	fixture.length = sizeof(object);
	ck_assert_ptr_nonnull(
		SHA256(object, sizeof(object), fixture.expected_digest));
	inode.phase = REFFS_V4_INODE_PREPARING;
	ck_assert_int_eq(reffs_v4_cold_preparing_validate_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 0);
	ck_assert_uint_eq(selected, 0);
	ck_assert_uint_eq(inode.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(fixture.fetches, 1);
	ck_assert_uint_eq(fixture.releases, 1);
	reffs_v4_manifest_free(result);
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(reffs_v4_cold_inode_join_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 -EACCES);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	inode.file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_cold_preparing_validate_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	inode.file_id[0] ^= 1;
	manifest[255] ^= 1;
	ck_assert_int_eq(reffs_v4_cold_preparing_validate_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	manifest[255] ^= 1;
	fixture.missing = true;
	ck_assert_int_eq(reffs_v4_cold_preparing_validate_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 -ENOENT);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	inode.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_cold_preparing_validate_stream(
				 &inode, slots, &fixture, stream_fetch,
				 stream_release, &result, &selected),
			 -EACCES);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
}
END_TEST

static void fixture_object_name(const uint8_t *object, size_t length,
				char name[69])
{
	static const char hex[] = "0123456789abcdef";
	uint8_t digest[SHA256_DIGEST_LENGTH];

	ck_assert_ptr_nonnull(SHA256(object, length, digest));
	memcpy(name, "obj-", 4);
	for (unsigned int i = 0; i < sizeof(digest); i++) {
		name[4 + 2 * i] = hex[digest[i] >> 4];
		name[5 + 2 * i] = hex[digest[i] & 15];
	}
	name[68] = '\0';
}

static void put_object_file(int dirfd, const char *name, const uint8_t *bytes,
			    size_t length)
{
	int fd = openat(dirfd, name, O_WRONLY | O_CREAT | O_EXCL, 0600);

	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(write(fd, bytes, length), length);
	ck_assert_int_eq(close(fd), 0);
}

START_TEST(test_generation_publish_reopen_and_retry)
{
	char path[] = "/home/loghyr/obj/reffs-v4-generation-publish-XXXXXX";
	char name[69];
	uint8_t bytes[171], digest[32], expected[32];
	const uint8_t *loaded = NULL;
	struct reffs_v4_cold_file_context context;
	size_t loaded_len = 0;
	bool linked = false;
	int dirfd, fd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	context.dirfd = dirfd;
	literal(bytes);
	fixture_object_name(bytes, sizeof(bytes), name);
	ck_assert_ptr_nonnull(SHA256(bytes, sizeof(bytes), expected));
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-first", bytes, sizeof(bytes),
				 digest, &linked),
			 0);
	ck_assert(linked);
	ck_assert_mem_eq(digest, expected, sizeof(digest));
	ck_assert_int_ne(faccessat(dirfd, "stage-first", F_OK, 0), 0);
	ck_assert_int_eq(reffs_v4_cold_file_fetch(&context, 0, 7, digest,
						  &loaded, &loaded_len),
			 0);
	ck_assert_uint_eq(loaded_len, sizeof(bytes));
	ck_assert_mem_eq(loaded, bytes, loaded_len);
	reffs_v4_cold_file_release(&context, loaded, loaded_len);
	linked = true;
	memset(digest, 0xa5, sizeof(digest));
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-retry", bytes, sizeof(bytes),
				 digest, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_mem_eq(digest, expected, sizeof(digest));
	ck_assert_int_ne(faccessat(dirfd, "stage-retry", F_OK, 0), 0);
	fd = openat(dirfd, name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	linked = true;
	memset(digest, 0xa5, sizeof(digest));
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-conflict", bytes, sizeof(bytes),
				 digest, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	for (size_t i = 0; i < sizeof(digest); i++)
		ck_assert_uint_eq(digest[i], 0xa5);
	ck_assert_int_ne(faccessat(dirfd, "stage-conflict", F_OK, 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, name, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_generation_publish_sync_cuts_and_bad_input)
{
	char path[] = "/home/loghyr/obj/reffs-v4-generation-publish-XXXXXX";
	char name[69];
	uint8_t bytes[171], digest[32];
	bool linked = true;
	int dirfd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	literal(bytes);
	fixture_object_name(bytes, sizeof(bytes), name);
	memset(digest, 0xa5, sizeof(digest));
	bytes[0] ^= 1;
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-bad", bytes, sizeof(bytes),
				 digest, &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_ne(faccessat(dirfd, "stage-bad", F_OK, 0), 0);
	bytes[0] ^= 1;
	fail_generation_file_sync = true;
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-file", bytes, sizeof(bytes),
				 digest, &linked),
			 -EIO);
	fail_generation_file_sync = false;
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(dirfd, "stage-file", F_OK, 0), 0);
	ck_assert_int_ne(faccessat(dirfd, name, F_OK, 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, "stage-file", 0), 0);
	fail_generation_directory_sync = true;
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-dir", bytes, sizeof(bytes),
				 digest, &linked),
			 -EIO);
	fail_generation_directory_sync = false;
	ck_assert(linked);
	ck_assert_int_eq(faccessat(dirfd, name, F_OK, 0), 0);
	ck_assert_int_ne(faccessat(dirfd, "stage-dir", F_OK, 0), 0);
	for (size_t i = 0; i < sizeof(digest); i++)
		ck_assert_uint_eq(digest[i], 0xa5);
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-retry", bytes, sizeof(bytes),
				 digest, &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(unlinkat(dirfd, name, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_initial_slot_publish_and_preparing_reopen)
{
	char path[] = "/home/loghyr/obj/reffs-v4-slot-publish-XXXXXX";
	char object_name[69];
	uint8_t object[171], raw_manifest[256], digest[32];
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_inode_record joined = { .inode_no = 99 };
	struct reffs_v4_manifest *result = NULL;
	unsigned int selected = 99;
	bool linked = false;
	int dirfd, fd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	literal(object);
	fixture_object_name(object, sizeof(object), object_name);
	matching_manifest_bytes(object, sizeof(object), raw_manifest);
	ck_assert_int_eq(reffs_v4_cold_file_publish_generation_at(
				 dirfd, "stage-object", object, sizeof(object),
				 digest, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-slot", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 0);
	ck_assert(linked);
	inode.phase = REFFS_V4_INODE_PREPARING;
	ck_assert_int_eq(
		reffs_v4_inode_publish_preparing_at(dirfd, "stage-inode",
						    "inode", &inode, &linked),
		0);
	ck_assert(linked);
	ck_assert_int_eq(close(dirfd), 0);
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	ck_assert_int_eq(reffs_v4_cold_file_validate_preparing_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 0);
	ck_assert_uint_eq(joined.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(selected, 0);
	reffs_v4_manifest_free(result);
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EACCES);
	ck_assert_ptr_eq(result, (void *)0x1);
	linked = true;
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-retry", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_ne(faccessat(dirfd, "stage-retry", F_OK, 0), 0);
	fd = openat(dirfd, "slot0", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-conflict", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_ne(faccessat(dirfd, "stage-conflict", F_OK, 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, "inode", 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, object_name, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_initial_slot_publish_sync_cuts)
{
	char path[] = "/home/loghyr/obj/reffs-v4-slot-publish-XXXXXX";
	uint8_t object[171], raw_manifest[256];
	bool linked = true;
	int dirfd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	literal(object);
	matching_manifest_bytes(object, sizeof(object), raw_manifest);
	raw_manifest[0] ^= 1;
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-bad", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_ne(faccessat(dirfd, "stage-bad", F_OK, 0), 0);
	raw_manifest[0] ^= 1;
	ck_assert_int_eq(symlinkat("missing-target", dirfd, "slot0"), 0);
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-symlink", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 -ELOOP);
	ck_assert(!linked);
	ck_assert_int_ne(faccessat(dirfd, "stage-symlink", F_OK, 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(symlinkat("missing-target", dirfd, "stage-existing"),
			 0);
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-existing", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 -EEXIST);
	ck_assert(!linked);
	ck_assert_int_ne(faccessat(dirfd, "slot0", F_OK, 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, "stage-existing", 0), 0);
	fail_slot_file_sync = true;
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-file", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 -EIO);
	fail_slot_file_sync = false;
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(dirfd, "stage-file", F_OK, 0), 0);
	ck_assert_int_ne(faccessat(dirfd, "slot0", F_OK, 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, "stage-file", 0), 0);
	fail_slot_directory_sync = true;
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-dir", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 -EIO);
	fail_slot_directory_sync = false;
	ck_assert(linked);
	ck_assert_int_eq(faccessat(dirfd, "slot0", F_OK, 0), 0);
	ck_assert_int_ne(faccessat(dirfd, "stage-dir", F_OK, 0), 0);
	ck_assert_int_eq(reffs_v4_cold_file_publish_initial_slot_at(
				 dirfd, "stage-retry", "slot0", raw_manifest,
				 sizeof(raw_manifest), &linked),
			 0);
	ck_assert(!linked);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_cold_file_provider_exact_and_changed_object)
{
	char path[] = "/tmp/reffs-v4-cold-XXXXXX", name[69];
	uint8_t object[171], manifest[256];
	const size_t object_len = 167;
	struct reffs_v4_inode_record inode = decoded_inode();
	struct reffs_v4_cold_slot slots[2];
	struct reffs_v4_cold_file_context context;
	struct reffs_v4_manifest *result = NULL;
	struct reffs_v4_generation changed = { 0 };
	unsigned int selected = 99;
	int dirfd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	context.dirfd = dirfd;
	literal(object);
	object[127] = 0; /* NONE: internal object digest remains required */
	object[131] = 0;
	memmove(object + 132, object + 136, 3);
	reseal(object, object_len);
	fixture_object_name(object, object_len, name);
	matching_manifest_bytes(object, object_len, manifest);
	slots[0] = (struct reffs_v4_cold_slot){ manifest, sizeof(manifest) };
	slots[1] = (struct reffs_v4_cold_slot){ NULL, 0 };
	put_object_file(dirfd, name, object, object_len);
	ck_assert_int_eq(
		reffs_v4_cold_inode_join_stream(
			&inode, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &result, &selected),
		0);
	ck_assert_uint_eq(selected, 0);
	reffs_v4_manifest_free(result);
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(unlinkat(dirfd, name, 0), 0);
	object[132] ^= 1;
	reseal(object, object_len); /* valid object, wrong named digest */
	ck_assert_int_eq(
		reffs_v4_generation_decode(object, object_len, &changed), 0);
	put_object_file(dirfd, name, object, object_len);
	ck_assert_int_eq(
		reffs_v4_cold_inode_join_stream(
			&inode, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &result, &selected),
		-EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_int_eq(unlinkat(dirfd, name, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_cold_file_provider_missing_short_and_symlink)
{
	char path[] = "/tmp/reffs-v4-cold-XXXXXX", name[69];
	uint8_t object[171];
	uint8_t digest[SHA256_DIGEST_LENGTH];
	const uint8_t *bytes = (void *)0x1;
	size_t length = 99;
	struct reffs_v4_cold_file_context context;
	int dirfd, ret;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	context.dirfd = dirfd;
	literal(object);
	fixture_object_name(object, sizeof(object), name);
	ck_assert_ptr_nonnull(SHA256(object, sizeof(object), digest));
	ret = reffs_v4_cold_file_fetch(&context, 0, 7, digest, &bytes, &length);
	ck_assert_int_eq(ret, -ENOENT);
	put_object_file(dirfd, name, object, 10);
	ret = reffs_v4_cold_file_fetch(&context, 0, 7, digest, &bytes, &length);
	ck_assert_int_eq(ret, -EBADMSG);
	ck_assert_ptr_eq(bytes, (void *)0x1);
	ck_assert_uint_eq(length, 99);
	ck_assert_int_eq(unlinkat(dirfd, name, 0), 0);
	ck_assert_int_eq(symlinkat("missing-target", dirfd, name), 0);
	ret = reffs_v4_cold_file_fetch(&context, 0, 7, digest, &bytes, &length);
	ck_assert_int_eq(ret, -ELOOP);
	ck_assert_ptr_eq(bytes, (void *)0x1);
	ck_assert_uint_eq(length, 99);
	ck_assert_int_eq(unlinkat(dirfd, name, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_cold_slot_file_reopen_and_phase_gate)
{
	char path[] = "/tmp/reffs-v4-cold-XXXXXX", object_name[69];
	uint8_t object[171], raw_manifest[256];
	uint8_t raw_inode[REFFS_V4_INODE_MAX_LEN];
	struct reffs_v4_inode_record inode = decoded_inode(), loaded = { 0 };
	struct reffs_v4_inode_record joined = { .inode_no = 99 };
	struct reffs_v4_cold_slot slots[2] = { 0 };
	struct reffs_v4_cold_file_context context;
	struct reffs_v4_manifest *result = NULL;
	unsigned int selected = 99;
	size_t inode_length = 0, slot_length = 0;
	const uint8_t *slot_bytes = NULL;
	int dirfd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	literal(object);
	fixture_object_name(object, sizeof(object), object_name);
	matching_manifest_bytes(object, sizeof(object), raw_manifest);
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, raw_inode,
					       sizeof(raw_inode),
					       &inode_length),
			 0);
	put_object_file(dirfd, "inode", raw_inode, inode_length);
	put_object_file(dirfd, "slot0", raw_manifest, sizeof(raw_manifest));
	put_object_file(dirfd, object_name, object, sizeof(object));
	ck_assert_int_eq(close(dirfd), 0);
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	context.dirfd = dirfd;
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 0);
	ck_assert_uint_eq(joined.inode_no, inode.inode_no);
	ck_assert_uint_eq(selected, 0);
	reffs_v4_manifest_free(result);
	joined.inode_no = 99;
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(reffs_v4_cold_file_validate_preparing_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EACCES);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_int_eq(reffs_v4_inode_read_at(dirfd, "inode", inode.store_id,
						inode.super_id, inode.inode_no,
						&loaded),
			 0);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(
				 dirfd, "slot0", &slot_bytes, &slot_length),
			 0);
	slots[0] = (struct reffs_v4_cold_slot){ slot_bytes, slot_length };
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(
				 dirfd, "slot1", &slot_bytes, &slot_length),
			 -ENOENT);
	ck_assert_int_eq(
		reffs_v4_cold_inode_join_stream(
			&loaded, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &result, &selected),
		0);
	ck_assert_uint_eq(selected, 0);
	reffs_v4_manifest_free(result);
	reffs_v4_cold_file_release(&context, slots[0].bytes, slots[0].length);
	/* A bad present second slot refuses the entire cold root. */
	uint8_t bad_slot[256];
	memcpy(bad_slot, raw_manifest, sizeof(bad_slot));
	bad_slot[255] ^= 1;
	put_object_file(dirfd, "slot1", bad_slot, sizeof(bad_slot));
	joined.inode_no = 99;
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EBADMSG);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_int_eq(unlinkat(dirfd, "slot1", 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, object_name, 0), 0);
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EBADMSG);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	put_object_file(dirfd, object_name, object, sizeof(object));
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EBADMSG);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	raw_manifest[255] ^= 1; /* named slot is present but seal is damaged */
	put_object_file(dirfd, "slot0", raw_manifest, sizeof(raw_manifest));
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(
				 dirfd, "slot0", &slot_bytes, &slot_length),
			 0);
	slots[0] = (struct reffs_v4_cold_slot){ slot_bytes, slot_length };
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(
		reffs_v4_cold_inode_join_stream(
			&loaded, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &result, &selected),
		-EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	reffs_v4_cold_file_release(&context, slots[0].bytes, slots[0].length);
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EBADMSG);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	raw_manifest[255] ^= 1;
	put_object_file(dirfd, "slot0", raw_manifest, sizeof(raw_manifest));
	ck_assert_int_eq(unlinkat(dirfd, "inode", 0), 0);
	inode.phase = REFFS_V4_INODE_PREPARING;
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, raw_inode,
					       sizeof(raw_inode),
					       &inode_length),
			 0);
	put_object_file(dirfd, "inode", raw_inode, inode_length);
	ck_assert_int_eq(close(dirfd), 0);
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	context.dirfd = dirfd;
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EACCES);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_int_eq(reffs_v4_cold_file_validate_preparing_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 0);
	ck_assert_uint_eq(joined.phase, REFFS_V4_INODE_PREPARING);
	ck_assert_uint_eq(selected, 0);
	reffs_v4_manifest_free(result);
	joined.inode_no = 99;
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(unlinkat(dirfd, object_name, 0), 0);
	ck_assert_int_eq(reffs_v4_cold_file_validate_preparing_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -EBADMSG);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	put_object_file(dirfd, object_name, object, sizeof(object));
	ck_assert_int_eq(reffs_v4_inode_read_at(dirfd, "inode", inode.store_id,
						inode.super_id, inode.inode_no,
						&loaded),
			 0);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(
				 dirfd, "slot0", &slot_bytes, &slot_length),
			 0);
	slots[0] = (struct reffs_v4_cold_slot){ slot_bytes, slot_length };
	result = (void *)0x1;
	selected = 99;
	ck_assert_int_eq(
		reffs_v4_cold_inode_join_stream(
			&loaded, slots, &context, reffs_v4_cold_file_fetch,
			reffs_v4_cold_file_release, &result, &selected),
		-EACCES);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	reffs_v4_cold_file_release(&context, slots[0].bytes, slots[0].length);
	ck_assert_int_eq(unlinkat(dirfd, "inode", 0), 0);
	ck_assert_int_eq(reffs_v4_cold_file_join_at(
				 dirfd, "inode", "slot0", "slot1",
				 inode.store_id, inode.super_id, inode.inode_no,
				 &joined, &result, &selected),
			 -ENOENT);
	ck_assert_uint_eq(joined.inode_no, 99);
	ck_assert_ptr_eq(result, (void *)0x1);
	ck_assert_uint_eq(selected, 99);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(unlinkat(dirfd, object_name, 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

START_TEST(test_cold_slot_file_missing_short_and_symlink)
{
	char path[] = "/tmp/reffs-v4-cold-XXXXXX";
	const uint8_t *bytes = (void *)0x1;
	size_t length = 99;
	int dirfd;

	ck_assert_ptr_nonnull(mkdtemp(path));
	dirfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
	ck_assert_int_ge(dirfd, 0);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(dirfd, "../slot0",
							 &bytes, &length),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(dirfd, "slot0/child",
							 &bytes, &length),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(dirfd, "slot0", &bytes,
							 &length),
			 -ENOENT);
	put_object_file(dirfd, "slot0", (const uint8_t *)"short", 5);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(dirfd, "slot0", &bytes,
							 &length),
			 -EBADMSG);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(symlinkat("missing-target", dirfd, "slot0"), 0);
	ck_assert_int_eq(reffs_v4_cold_file_read_slot_at(dirfd, "slot0", &bytes,
							 &length),
			 -ELOOP);
	ck_assert_ptr_eq(bytes, (void *)0x1);
	ck_assert_uint_eq(length, 99);
	ck_assert_int_eq(unlinkat(dirfd, "slot0", 0), 0);
	ck_assert_int_eq(close(dirfd), 0);
	ck_assert_int_eq(rmdir(path), 0);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4_generation_codec");
	TCase *tc = tcase_create("read_only");
	SRunner *runner;
	int failed;

	tcase_add_test(tc, test_independent_crc32c_object);
	tcase_add_test(tc, test_encode_matches_independent_object);
	tcase_add_test(tc, test_length_identity_and_seal_refusals);
	tcase_add_test(tc, test_canonical_checksum_and_algorithm_refusals);
	tcase_add_test(tc, test_none_retains_sealed_payload);
	tcase_add_test(tc, test_manifest_object_join);
	tcase_add_test(tc, test_join_rejects_wrong_reference_and_missing_role);
	tcase_add_test(tc, test_join_rejects_all_parent_identity_mismatches);
	tcase_add_test(tc, test_join_requires_valid_full_object);
	tcase_add_test(tc, test_cold_select_one_and_two_valid_slots);
	tcase_add_test(
		tc,
		test_cold_select_refuses_incomplete_or_invalid_present_slot);
	tcase_add_test(tc, test_cold_select_refuses_conflicting_slots);
	tcase_add_test(tc, test_cold_select_requires_unique_object_keys);
	tcase_add_test(tc,
		       test_cold_select_checks_private_and_predecessor_refs);
	tcase_add_test(tc, test_cold_inode_enabled_exact_root);
	tcase_add_test(tc, test_cold_file_format_selection);
	tcase_add_test(tc,
		       test_cold_inode_none_generation_uses_internal_integrity);
	tcase_add_test(tc, test_cold_inode_preparing_never_selects);
	tcase_add_test(tc, test_cold_inode_all_identity_components_required);
	tcase_add_test(tc, test_cold_inode_enabled_requires_complete_root);
	tcase_add_test(tc, test_cold_stream_bounds_live_object_and_selects);
	tcase_add_test(tc, test_cold_stream_release_on_refusal);
	tcase_add_test(tc, test_cold_inode_stream_phase_and_identity);
	tcase_add_test(tc,
		       test_cold_preparing_stream_validates_without_admission);
	tcase_add_test(tc, test_cold_file_provider_exact_and_changed_object);
	tcase_add_test(tc, test_generation_publish_reopen_and_retry);
	tcase_add_test(tc, test_generation_publish_sync_cuts_and_bad_input);
	tcase_add_test(tc, test_initial_slot_publish_and_preparing_reopen);
	tcase_add_test(tc, test_initial_slot_publish_sync_cuts);
	tcase_add_test(tc, test_cold_file_provider_missing_short_and_symlink);
	tcase_add_test(tc, test_cold_slot_file_reopen_and_phase_gate);
	tcase_add_test(tc, test_cold_slot_file_missing_short_and_symlink);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
