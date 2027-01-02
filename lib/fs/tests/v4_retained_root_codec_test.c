/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <check.h>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include "reffs/v4_retained_root_codec.h"

/* Independently packed big-endian fields and domain-separated SHA-256. */
static const char manifest_hex[] =
	"464d4e34000400010000007c00000000000000e4"
	"0102030405060708090a0b0c0d0e0f10"
	"1112131415161718191a1b1c1d1e1f20"
	"2122232425262728292a2b2c2d2e2f30"
	"3132333435363738393a3b3c3d3e3f40"
	"000000000000001100000000000000020000100000000001"
	"00000000000000010000000100000000"
	"0000000000000000"
	"4142434445464748494a4b4c4d4e4f50"
	"00000000000000000000000000000000"
	"00000000000000000000000000000000"
	"00000001000000090000030000000000"
	"f7bd4ea8d68c95355274bbbf03100600"
	"a88434c5f9f74adb50f0896f7511c39f";

static const char current_hex[] = "4643553400040001"
				  "0102030405060708090a0b0c0d0e0f10"
				  "2122232425262728292a2b2c2d2e2f30"
				  "3132333435363738393a3b3c3d3e3f40"
				  "0000000000000002"
				  "f9d7621439e9986d4e59efb59682d16"
				  "d4758d9dccd844f1a51ca3749661bf8f6"
				  "8c62bb2759f82a8230fd367993cc3b13"
				  "4847be38f4d6b5d885f83c9fe08fb8a1";

static uint8_t nibble(char c)
{
	return c <= '9' ? c - '0' : c - 'a' + 10;
}

static void literal(const char *hex, uint8_t *bytes, size_t length)
{
	ck_assert_uint_eq(strlen(hex), length * 2);
	for (size_t i = 0; i < length; i++)
		bytes[i] = nibble(hex[2 * i]) << 4 | nibble(hex[2 * i + 1]);
}

static struct reffs_v4_retained_manifest *one_row(void)
{
	struct reffs_v4_retained_manifest *manifest =
		calloc(1, sizeof(*manifest) + sizeof(manifest->rows[0]));

	ck_assert_ptr_nonnull(manifest);
	for (size_t i = 0; i < 16; i++) {
		manifest->store_id[i] = i + 1;
		manifest->super_id[i] = i + 17;
		manifest->file_id[i] = i + 33;
		manifest->manifest_id[i] = i + 49;
		manifest->rows[0].visible_id[i] = i + 65;
	}
	manifest->inode_no = 17;
	manifest->sequence = 2;
	manifest->nominal_stride = 4096;
	manifest->checksum_algorithm = 1;
	manifest->high_water = 1;
	manifest->count = 1;
	manifest->rows[0].guard_generation = 1;
	manifest->rows[0].guard_writer = 9;
	manifest->rows[0].visible_phase = 3;
	return manifest;
}

static struct reffs_v4_retained_manifest *two_rows(void)
{
	struct reffs_v4_retained_manifest *first = one_row();
	struct reffs_v4_retained_manifest *pair =
		calloc(1, sizeof(*pair) + 2 * sizeof(pair->rows[0]));

	ck_assert_ptr_nonnull(pair);
	memcpy(pair, first, sizeof(*first) + sizeof(first->rows[0]));
	pair->count = 2;
	pair->high_water = 3;
	pair->rows[1].index = 2;
	pair->rows[1].successor_id[0] = 0x81;
	pair->rows[1].successor_phase = 1;
	free(first);
	return pair;
}

static size_t encoded_root(const struct reffs_v4_retained_manifest *manifest,
			   uint8_t bytes[300], uint8_t current_bytes[128])
{
	struct reffs_v4_retained_current current = { 0 };
	size_t length = 0;

	ck_assert_int_eq(reffs_v4_retained_manifest_encode(manifest, bytes, 300,
							   &length),
			 0);
	memcpy(current.store_id, manifest->store_id, 16);
	memcpy(current.file_id, manifest->file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(SHA256(bytes, length, current.manifest_digest));
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	return length;
}

static void reseal(uint8_t *bytes, size_t length, const char *domain)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int written = 0;

	ck_assert_ptr_nonnull(ctx);
	ck_assert(EVP_DigestInit_ex(ctx, EVP_sha256(), NULL));
	ck_assert(EVP_DigestUpdate(ctx, domain, strlen(domain)));
	ck_assert(EVP_DigestUpdate(ctx, bytes, length - 32));
	ck_assert(EVP_DigestFinal_ex(ctx, bytes + length - 32, &written));
	ck_assert_uint_eq(written, 32);
	EVP_MD_CTX_free(ctx);
}

START_TEST(test_manifest_literal_and_roundtrip)
{
	struct reffs_v4_retained_manifest *source = one_row(), *decoded = NULL;
	uint8_t expected[228], actual[228];
	size_t written = 0;

	literal(manifest_hex, expected, sizeof(expected));
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 source, actual, sizeof(actual), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(expected));
	ck_assert_mem_eq(actual, expected, sizeof(expected));
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(
				 expected, sizeof(expected), 1, &decoded),
			 0);
	ck_assert_uint_eq(decoded->rows[0].guard_writer, 9);
	ck_assert_uint_eq(decoded->rows[0].visible_phase, 3);
	ck_assert_uint_eq(decoded->high_water, 1);
	reffs_v4_retained_manifest_free(decoded);
	free(source);
}
END_TEST

START_TEST(test_manifest_empty_and_ordered_rows)
{
	struct reffs_v4_retained_manifest *source = one_row();
	struct reffs_v4_retained_manifest *empty, *pair, *decoded = NULL;
	uint8_t bytes[300];
	size_t written = 0;

	empty = calloc(1, sizeof(*empty));
	ck_assert_ptr_nonnull(empty);
	memcpy(empty, source, sizeof(*empty));
	empty->count = 0;
	empty->high_water = 0;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 empty, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, 156);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, written, 0,
							   &decoded),
			 0);
	ck_assert_uint_eq(decoded->count, 0);
	reffs_v4_retained_manifest_free(decoded);
	decoded = NULL;

	pair = calloc(1, sizeof(*pair) + 2 * sizeof(pair->rows[0]));
	ck_assert_ptr_nonnull(pair);
	memcpy(pair, source, sizeof(*source) + sizeof(source->rows[0]));
	pair->count = 2;
	pair->high_water = 3;
	pair->rows[1].index = 2;
	pair->rows[1].successor_phase = 1;
	pair->rows[1].successor_id[0] = 0x81;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 pair, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, 300);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, written, 2,
							   &decoded),
			 0);
	ck_assert_uint_eq(decoded->rows[1].index, 2);
	ck_assert_uint_eq(decoded->rows[1].successor_phase, 1);
	reffs_v4_retained_manifest_free(decoded);
	decoded = (void *)0x1;
	pair->rows[1].index = 0;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 pair, bytes, sizeof(bytes), &written),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, 299, 2,
							   &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(decoded, (void *)0x1);
	free(pair);
	free(empty);
	free(source);
}
END_TEST

START_TEST(test_manifest_refusal_preserves_outputs)
{
	struct reffs_v4_retained_manifest *source = one_row();
	struct reffs_v4_retained_manifest *decoded = (void *)0x1;
	uint8_t bytes[228], before[228];
	size_t written = 77;

	literal(manifest_hex, bytes, sizeof(bytes));
	memset(before, 0xa5, sizeof(before));
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 source, before, sizeof(before) - 1, &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 77);
	for (size_t i = 0; i < sizeof(before); i++)
		ck_assert_uint_eq(before[i], 0xa5);
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, sizeof(bytes),
							   0, &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(decoded, (void *)0x1);
	bytes[sizeof(bytes) - 1] ^= 1; /* Sealed bytes must match. */
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, sizeof(bytes),
							   1, &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(decoded, (void *)0x1);
	bytes[sizeof(bytes) - 1] ^= 1;
	bytes[19] ^= 1; /* Exact total length is required. */
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, sizeof(bytes),
							   1, &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(decoded, (void *)0x1);
	bytes[19] ^= 1;
	bytes[124 + 66] = 1; /* visible phase is not COMMITTED. */
	reseal(bytes, sizeof(bytes), "REFFS-CHUNK-MANIFEST-V4");
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, sizeof(bytes),
							   1, &decoded),
			 -EBADMSG);
	ck_assert_ptr_eq(decoded, (void *)0x1);
	bytes[124 + 66] = 3;
	bytes[124 + 67] = 1; /* reserved byte */
	reseal(bytes, sizeof(bytes), "REFFS-CHUNK-MANIFEST-V4");
	ck_assert_int_eq(reffs_v4_retained_manifest_decode(bytes, sizeof(bytes),
							   1, &decoded),
			 -EBADMSG);
	source->rows[0].visible_phase = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 source, before, sizeof(before), &written),
			 -EINVAL);
	ck_assert_uint_eq(written, 77);
	free(source);
}
END_TEST

START_TEST(test_current_literal_and_roundtrip)
{
	struct reffs_v4_retained_manifest *manifest = one_row();
	struct reffs_v4_retained_current current = { 0 }, decoded = { 0 };
	uint8_t expected[128], actual[128], manifest_bytes[228];
	size_t written = 0;

	literal(current_hex, expected, sizeof(expected));
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 manifest, manifest_bytes,
				 sizeof(manifest_bytes), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(manifest_bytes));
	memcpy(current.store_id, manifest->store_id, 16);
	memcpy(current.file_id, manifest->file_id, 16);
	memcpy(current.manifest_id, manifest->manifest_id, 16);
	current.sequence = manifest->sequence;
	ck_assert_ptr_nonnull(
		SHA256(manifest_bytes, written, current.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&current, actual), 0);
	ck_assert_mem_eq(actual, expected, sizeof(expected));
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 expected, sizeof(expected), &decoded),
			 0);
	ck_assert_mem_eq(&decoded, &current, sizeof(current));
	free(manifest);
}
END_TEST

START_TEST(test_current_refusal_preserves_output)
{
	struct reffs_v4_retained_current result, before;
	uint8_t bytes[128];

	literal(current_hex, bytes, sizeof(bytes));
	memset(&result, 0xa5, sizeof(result));
	before = result;
	bytes[127] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_current_decode(bytes, sizeof(bytes),
							  &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	bytes[127] ^= 1;
	memset(bytes + 8, 0, 16);
	reseal(bytes, sizeof(bytes), "REFFS-CHUNK-CURRENT-V4");
	ck_assert_int_eq(reffs_v4_retained_current_decode(bytes, sizeof(bytes),
							  &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	memset(bytes, 0xa5, sizeof(bytes));
	memset(result.store_id, 0, 16);
	ck_assert_int_eq(reffs_v4_retained_current_encode(&result, bytes),
			 -EINVAL);
	for (size_t i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 bytes, sizeof(bytes) - 1, &result),
			 -EINVAL);
}
END_TEST

static struct reffs_v4_inode_record matching_inode(void)
{
	struct reffs_v4_inode_record inode = { 0 };

	for (size_t i = 0; i < 16; i++) {
		inode.store_id[i] = i + 1;
		inode.super_id[i] = i + 17;
		inode.file_id[i] = i + 33;
	}
	inode.inode_no = 17;
	inode.revision = 1;
	inode.phase = REFFS_V4_INODE_PREPARING;
	inode.metadata.nlink = 1;
	inode.metadata.mode = S_IFREG | 0600;
	return inode;
}

static int join_literal(const struct reffs_v4_inode_record *inode,
			uint32_t max_rows,
			struct reffs_v4_retained_manifest **result)
{
	uint8_t manifest[228], current[128];

	literal(manifest_hex, manifest, sizeof(manifest));
	literal(current_hex, current, sizeof(current));
	return reffs_v4_retained_root_join(inode, current, sizeof(current),
					   manifest, sizeof(manifest), max_rows,
					   result);
}

START_TEST(test_join_matching_binding)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_inode_record decoded_inode = { 0 };
	struct reffs_v4_retained_manifest *result = NULL;
	uint8_t inode_bytes[REFFS_V4_INODE_MIN_LEN];
	size_t inode_length = 0;

	ck_assert_int_eq(reffs_v4_inode_encode(&inode, inode_bytes,
					       sizeof(inode_bytes),
					       &inode_length),
			 0);
	ck_assert_uint_eq(inode_length, sizeof(inode_bytes));
	ck_assert_int_eq(reffs_v4_inode_decode(inode_bytes, inode_length,
					       &decoded_inode),
			 0);
	ck_assert_int_eq(join_literal(&decoded_inode, 1, &result), 0);
	ck_assert_ptr_nonnull(result);
	ck_assert_uint_eq(result->inode_no, 17);
	ck_assert_uint_eq(result->count, 1);
	reffs_v4_retained_manifest_free(result);
	result = NULL;
	inode.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_inode_encode(&inode, inode_bytes,
					       sizeof(inode_bytes),
					       &inode_length),
			 0);
	ck_assert_int_eq(reffs_v4_inode_decode(inode_bytes, inode_length,
					       &decoded_inode),
			 0);
	ck_assert_int_eq(join_literal(&decoded_inode, 1, &result), 0);
	reffs_v4_retained_manifest_free(result);
}
END_TEST

START_TEST(test_join_refuses_inode_binding_mismatch)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *result = (void *)0x1;

	inode.store_id[0] ^= 1;
	ck_assert_int_eq(join_literal(&inode, 1, &result), -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	inode = matching_inode();
	inode.super_id[0] ^= 1;
	ck_assert_int_eq(join_literal(&inode, 1, &result), -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	inode = matching_inode();
	inode.file_id[0] ^= 1;
	ck_assert_int_eq(join_literal(&inode, 1, &result), -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	inode = matching_inode();
	inode.inode_no++;
	ck_assert_int_eq(join_literal(&inode, 1, &result), -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	inode = matching_inode();
	inode.phase = 7;
	ck_assert_int_eq(join_literal(&inode, 1, &result), -EINVAL);
	ck_assert_ptr_eq(result, (void *)0x1);
}
END_TEST

START_TEST(test_join_refuses_selector_or_manifest_mismatch)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *result = (void *)0x1;
	uint8_t manifest[228], current_bytes[128];
	struct reffs_v4_retained_current current;

	literal(manifest_hex, manifest, sizeof(manifest));
	literal(current_hex, current_bytes, sizeof(current_bytes));
	ck_assert_int_eq(reffs_v4_retained_current_decode(current_bytes,
							  sizeof(current_bytes),
							  &current),
			 0);
	current.store_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current_bytes, sizeof(current_bytes),
				 manifest, sizeof(manifest), 1, &result),
			 -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	current.store_id[0] ^= 1;
	current.file_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current_bytes, sizeof(current_bytes),
				 manifest, sizeof(manifest), 1, &result),
			 -EBADMSG);
	current.file_id[0] ^= 1;
	current.manifest_id[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current_bytes, sizeof(current_bytes),
				 manifest, sizeof(manifest), 1, &result),
			 -EBADMSG);
	current.manifest_id[0] ^= 1;
	current.sequence++;
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current_bytes, sizeof(current_bytes),
				 manifest, sizeof(manifest), 1, &result),
			 -EBADMSG);
	current.sequence--;
	current.manifest_digest[0] ^= 1;
	ck_assert_int_eq(
		reffs_v4_retained_current_encode(&current, current_bytes), 0);
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current_bytes, sizeof(current_bytes),
				 manifest, sizeof(manifest), 1, &result),
			 -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
}
END_TEST

START_TEST(test_join_refuses_damaged_bytes_and_bound)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *result = (void *)0x1;
	uint8_t manifest[228], current[128];

	literal(manifest_hex, manifest, sizeof(manifest));
	literal(current_hex, current, sizeof(current));
	ck_assert_int_eq(join_literal(&inode, 0, &result), -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
	current[127] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current, sizeof(current), manifest,
				 sizeof(manifest), 1, &result),
			 -EBADMSG);
	current[127] ^= 1;
	manifest[227] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, current, sizeof(current), manifest,
				 sizeof(manifest), 1, &result),
			 -EBADMSG);
	ck_assert_ptr_eq(result, (void *)0x1);
}
END_TEST

static size_t successor_bytes(struct reffs_v4_retained_manifest *successor,
			      uint8_t bytes[228])
{
	size_t length = 0;

	ck_assert_int_eq(reffs_v4_retained_manifest_encode(successor, bytes,
							   228, &length),
			 0);
	ck_assert_uint_eq(length, 228);
	return length;
}

START_TEST(test_successor_current_plan_joins_next_root)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *successor = one_row();
	struct reffs_v4_retained_manifest *joined = NULL;
	struct reffs_v4_retained_current current;
	uint8_t old_manifest[228], old_current[128], next_manifest[228];
	uint8_t next_current[128], digest[32];
	size_t next_len;

	inode.phase = REFFS_V4_INODE_ENABLED;
	literal(manifest_hex, old_manifest, sizeof(old_manifest));
	literal(current_hex, old_current, sizeof(old_current));
	successor->sequence = 3;
	successor->manifest_id[0] ^= 1;
	successor->rows[0].guard_generation = 2;
	next_len = successor_bytes(successor, next_manifest);
	ck_assert_int_eq(reffs_v4_retained_successor_current_plan(
				 &inode, old_current, sizeof(old_current),
				 old_manifest, sizeof(old_manifest),
				 next_manifest, next_len, 1, next_current),
			 0);
	ck_assert_int_eq(reffs_v4_retained_current_decode(
				 next_current, sizeof(next_current), &current),
			 0);
	ck_assert_uint_eq(current.sequence, 3);
	ck_assert_mem_eq(current.manifest_id, successor->manifest_id, 16);
	ck_assert_ptr_nonnull(SHA256(next_manifest, next_len, digest));
	ck_assert_mem_eq(current.manifest_digest, digest, sizeof(digest));
	ck_assert_int_eq(reffs_v4_retained_root_join(
				 &inode, next_current, sizeof(next_current),
				 next_manifest, next_len, 1, &joined),
			 0);
	ck_assert_uint_eq(joined->rows[0].guard_generation, 2);
	reffs_v4_retained_manifest_free(joined);
	free(successor);
}
END_TEST

START_TEST(test_successor_current_plan_refusals_preserve_output)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *successor = one_row();
	uint8_t old_manifest[228], old_current[128], next_manifest[228];
	uint8_t out[128], before[128];
	size_t next_len;

	inode.phase = REFFS_V4_INODE_ENABLED;
	literal(manifest_hex, old_manifest, sizeof(old_manifest));
	literal(current_hex, old_current, sizeof(old_current));
	successor->sequence = 3;
	successor->manifest_id[0] ^= 1;
	memset(out, 0xa5, sizeof(out));
	memcpy(before, out, sizeof(out));
#define PLAN_REFUSAL()                                                        \
	do {                                                                  \
		next_len = successor_bytes(successor, next_manifest);         \
		ck_assert_int_ne(reffs_v4_retained_successor_current_plan(    \
					 &inode, old_current,                 \
					 sizeof(old_current), old_manifest,   \
					 sizeof(old_manifest), next_manifest, \
					 next_len, 1, out),                   \
				 0);                                          \
		ck_assert_mem_eq(out, before, sizeof(out));                   \
	} while (0)
	successor->sequence = 4;
	PLAN_REFUSAL();
	successor->sequence = 3;
	successor->manifest_id[0] ^= 1;
	PLAN_REFUSAL();
	successor->manifest_id[0] ^= 1;
	successor->nominal_stride++;
	PLAN_REFUSAL();
	successor->nominal_stride--;
	successor->file_id[0] ^= 1;
	PLAN_REFUSAL();
	successor->file_id[0] ^= 1;
	old_current[127] ^= 1;
	PLAN_REFUSAL();
	old_current[127] ^= 1;
	inode.phase = REFFS_V4_INODE_PREPARING;
	PLAN_REFUSAL();
#undef PLAN_REFUSAL
	inode.phase = REFFS_V4_INODE_ENABLED;
	{
		struct reffs_v4_retained_manifest *old = one_row();
		struct reffs_v4_retained_current selected = { 0 };
		size_t old_len = 0;

		old->high_water = 2;
		ck_assert_int_eq(reffs_v4_retained_manifest_encode(
					 old, old_manifest,
					 sizeof(old_manifest), &old_len),
				 0);
		memcpy(selected.store_id, old->store_id, 16);
		memcpy(selected.file_id, old->file_id, 16);
		memcpy(selected.manifest_id, old->manifest_id, 16);
		selected.sequence = old->sequence;
		ck_assert_ptr_nonnull(SHA256(old_manifest, old_len,
					     selected.manifest_digest));
		ck_assert_int_eq(reffs_v4_retained_current_encode(&selected,
								  old_current),
				 0);
		next_len = successor_bytes(successor, next_manifest);
		ck_assert_int_eq(reffs_v4_retained_successor_current_plan(
					 &inode, old_current,
					 sizeof(old_current), old_manifest,
					 old_len, next_manifest, next_len, 1,
					 out),
				 -EBADMSG);
		ck_assert_mem_eq(out, before, sizeof(out));
		old->sequence = UINT64_MAX;
		selected.sequence = UINT64_MAX;
		ck_assert_int_eq(reffs_v4_retained_manifest_encode(
					 old, old_manifest,
					 sizeof(old_manifest), &old_len),
				 0);
		ck_assert_ptr_nonnull(SHA256(old_manifest, old_len,
					     selected.manifest_digest));
		ck_assert_int_eq(reffs_v4_retained_current_encode(&selected,
								  old_current),
				 0);
		ck_assert_int_eq(reffs_v4_retained_successor_current_plan(
					 &inode, old_current,
					 sizeof(old_current), old_manifest,
					 old_len, next_manifest, next_len, 1,
					 out),
				 -EBADMSG);
		ck_assert_mem_eq(out, before, sizeof(out));
		free(old);
	}
	free(successor);
}
END_TEST

START_TEST(test_write_delta_exact_overlay_and_insertion)
{
	struct reffs_v4_retained_manifest *old = two_rows();
	struct reffs_v4_retained_manifest *next =
		calloc(1, sizeof(*next) + 3 * sizeof(next->rows[0]));
	const uint64_t first[] = { 0 }, both[] = { 0, 2 }, added[] = { 3 };

	ck_assert_ptr_nonnull(next);
	memcpy(next, old, sizeof(*old) + 2 * sizeof(old->rows[0]));
	next->sequence++;
	next->manifest_id[0] ^= 1;
	next->rows[0].guard_generation++;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG); /* A guard alone is not a WRITE. */
	next->rows[0].successor_id[0] = 0x83;
	next->rows[0].successor_phase = 1;
	ck_assert_int_eq(
		reffs_v4_retained_write_delta_validate(old, next, first, 1), 0);
	memcpy(next->rows[0].successor_id, old->rows[0].visible_id, 16);
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG); /* Re-selecting an old ID is not fresh. */
	memset(next->rows[0].successor_id, 0, 16);
	next->rows[0].successor_id[0] = 0x83;
	next->rows[1].guard_writer++;
	next->rows[1].successor_id[0] = 0x84;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG);
	ck_assert_int_eq(
		reffs_v4_retained_write_delta_validate(old, next, both, 2), 0);
	next->rows[1].guard_writer--;
	next->rows[1].successor_id[0] = 0x81;
	next->rows[0].guard_generation--;
	next->rows[0].successor_id[0] = 0;
	next->rows[0].successor_phase = 0;
	next->count = 3;
	next->high_water = 4;
	next->rows[2].index = 3;
	next->rows[2].successor_id[0] = 0x82;
	next->rows[2].successor_phase = 1;
	ck_assert_int_eq(
		reffs_v4_retained_write_delta_validate(old, next, added, 1), 0);
	next->high_water = 5; /* A WRITE cannot invent a trailing hole. */
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								added, 1),
			 -EBADMSG);
	next->high_water = 4;
	next->count = 1; /* Removing a retained row is not a WRITE overlay. */
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								added, 1),
			 -EBADMSG);
	free(next);
	free(old);
}
END_TEST

START_TEST(test_write_delta_refuses_inexact_set_and_root_drift)
{
	struct reffs_v4_retained_manifest *old = two_rows();
	struct reffs_v4_retained_manifest *next = two_rows();
	const uint64_t first[] = { 0 }, absent[] = { 1 };
	const uint64_t duplicate[] = { 0, 0 }, reversed[] = { 2, 0 };
	const uint64_t beyond[] = { 3 };

	next->sequence++;
	next->manifest_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG); /* Listed row did not change. */
	next->rows[0].guard_generation++;
	next->rows[0].successor_id[0] = 0x83;
	next->rows[0].successor_phase = 1;
	next->high_water = 4;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG);
	next->high_water = 3;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								absent, 1),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								duplicate, 2),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								reversed, 2),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								beyond, 1),
			 -EINVAL);
	next->file_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG);
	next->file_id[0] ^= 1;
	next->nominal_stride++;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG);
	next->nominal_stride--;
	next->sequence++;
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EBADMSG);
	next->sequence--;
	old->rows[1].index = 0; /* Invalid prior shape is not a basis. */
	ck_assert_int_eq(reffs_v4_retained_write_delta_validate(old, next,
								first, 1),
			 -EINVAL);
	free(next);
	free(old);
}
END_TEST

START_TEST(test_write_current_plan_requires_exact_delta)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *old = two_rows();
	struct reffs_v4_retained_manifest *next = two_rows();
	struct reffs_v4_retained_current selected = { 0 };
	const uint64_t changed[] = { 0 };
	uint8_t old_bytes[300], next_bytes[300], current[128];
	uint8_t out[128], before[128], expected[128];
	size_t old_len = 0, next_len = 0;

	inode.phase = REFFS_V4_INODE_ENABLED;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(
				 old, old_bytes, sizeof(old_bytes), &old_len),
			 0);
	ck_assert_uint_eq(old_len, sizeof(old_bytes));
	memcpy(selected.store_id, old->store_id, 16);
	memcpy(selected.file_id, old->file_id, 16);
	memcpy(selected.manifest_id, old->manifest_id, 16);
	selected.sequence = old->sequence;
	ck_assert_ptr_nonnull(
		SHA256(old_bytes, old_len, selected.manifest_digest));
	ck_assert_int_eq(reffs_v4_retained_current_encode(&selected, current),
			 0);
	next->sequence++;
	next->manifest_id[0] ^= 1;
	next->rows[0].guard_generation++;
	next->rows[0].successor_id[0] = 0x83;
	next->rows[0].successor_phase = 1;
	next->rows[1].guard_writer++;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, next_bytes,
							   sizeof(next_bytes),
							   &next_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_successor_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, expected),
			 0);
	memset(out, 0xa5, sizeof(out));
	memcpy(before, out, sizeof(out));
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, changed, 1,
				 out),
			 -EBADMSG);
	ck_assert_mem_eq(out, before, sizeof(out));
	next->rows[1].guard_writer--;
	next->rows[0].successor_id[0] = 0;
	next->rows[0].successor_phase = 0;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, next_bytes,
							   sizeof(next_bytes),
							   &next_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, changed, 1,
				 out),
			 -EBADMSG);
	ck_assert_mem_eq(out, before, sizeof(out));
	next->rows[0].successor_id[0] = 0x83;
	next->rows[0].successor_phase = 1;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, next_bytes,
							   sizeof(next_bytes),
							   &next_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_successor_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, expected),
			 0);
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, changed, 1,
				 out),
			 0);
	ck_assert_mem_eq(out, expected, sizeof(out));
	next->high_water++;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, next_bytes,
							   sizeof(next_bytes),
							   &next_len),
			 0);
	memcpy(out, before, sizeof(out));
	ck_assert_int_eq(reffs_v4_retained_write_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, changed, 1,
				 out),
			 -EBADMSG);
	ck_assert_mem_eq(out, before, sizeof(out));
	next->high_water--;
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, next_bytes,
							   sizeof(next_bytes),
							   &next_len),
			 0);
	next_bytes[next_len - 1] ^= 1;
	ck_assert_int_ne(reffs_v4_retained_write_current_plan(
				 &inode, current, sizeof(current), old_bytes,
				 old_len, next_bytes, next_len, 2, changed, 1,
				 out),
			 0);
	ck_assert_mem_eq(out, before, sizeof(out));
	free(next);
	free(old);
}
END_TEST

START_TEST(test_lifecycle_finalize_exact_row_and_selector)
{
	struct reffs_v4_inode_record inode = matching_inode();
	struct reffs_v4_retained_manifest *old = two_rows();
	struct reffs_v4_retained_manifest *next = two_rows();
	const uint64_t changed[] = { 2 }, missing[] = { 1 };
	uint8_t old_bytes[300], next_bytes[300], old_current[128];
	uint8_t out[128], before[128];
	size_t old_len, next_len = 0;

	inode.phase = REFFS_V4_INODE_ENABLED;
	old_len = encoded_root(old, old_bytes, old_current);
	next->sequence++;
	next->manifest_id[0] ^= 1;
	next->rows[1].successor_phase = 2;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE, changed,
				 1),
			 0);
	ck_assert_int_eq(reffs_v4_retained_manifest_encode(next, next_bytes,
							   sizeof(next_bytes),
							   &next_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_current_plan(
				 &inode, old_current, sizeof(old_current),
				 old_bytes, old_len, next_bytes, next_len, 2,
				 REFFS_V4_RETAINED_FINALIZE, changed, 1, out),
			 0);
	ck_assert_mem_ne(out, old_current, sizeof(out));
	memset(out, 0xa5, sizeof(out));
	memcpy(before, out, sizeof(before));
	ck_assert_int_eq(reffs_v4_retained_lifecycle_current_plan(
				 &inode, old_current, sizeof(old_current),
				 old_bytes, old_len, next_bytes, next_len, 2,
				 REFFS_V4_RETAINED_FINALIZE, missing, 1, out),
			 -EBADMSG);
	ck_assert_mem_eq(out, before, sizeof(out));
	next->rows[0].guard_writer++;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE, changed,
				 1),
			 -EBADMSG);
	next->rows[0].guard_writer--;
	next->rows[1].successor_phase = 1;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE, changed,
				 1),
			 -EBADMSG);
	free(next);
	free(old);
}
END_TEST

START_TEST(test_lifecycle_commit_retains_visible_and_empty_prior)
{
	struct reffs_v4_retained_manifest *old = two_rows();
	struct reffs_v4_retained_manifest *next = two_rows();
	const uint64_t first[] = { 0 }, second[] = { 2 };
	uint8_t saved_visible[16];

	old->rows[0].successor_id[0] = 0x81;
	old->rows[0].successor_phase = 2;
	old->rows[0].guard_generation = 2;
	memcpy(next, old, sizeof(*old) + 2 * sizeof(old->rows[0]));
	next->sequence++;
	next->manifest_id[0] ^= 1;
	memcpy(saved_visible, old->rows[0].visible_id, 16);
	memcpy(next->rows[0].predecessor_id, saved_visible, 16);
	memcpy(next->rows[0].visible_id, old->rows[0].successor_id, 16);
	memset(next->rows[0].successor_id, 0, 16);
	next->rows[0].successor_phase = 0;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_COMMIT, first, 1),
			 0);
	ck_assert_mem_eq(next->rows[0].predecessor_id, saved_visible, 16);
	ck_assert_mem_eq(next->rows[0].visible_id, old->rows[0].successor_id,
			 16);
	next->rows[0].predecessor_id[0] ^= 1;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_COMMIT, first, 1),
			 -EBADMSG);
	next->rows[0].predecessor_id[0] ^= 1;
	old->rows[0].predecessor_id[0] = 0x70;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_COMMIT, first, 1),
			 -EBADMSG);
	old->rows[0].predecessor_id[0] = 0;
	old->rows[1].successor_phase = 2;
	next->rows[0] = old->rows[0];
	next->rows[1] = old->rows[1];
	memcpy(next->rows[1].visible_id, old->rows[1].successor_id, 16);
	memset(next->rows[1].successor_id, 0, 16);
	next->rows[1].visible_phase = 3;
	next->rows[1].successor_phase = 0;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_COMMIT, second,
				 1),
			 0);
	ck_assert_mem_eq(next->rows[1].predecessor_id, old->rows[1].visible_id,
			 16);
	free(next);
	free(old);
}
END_TEST

START_TEST(test_lifecycle_refuses_invalid_phase_and_index_set)
{
	struct reffs_v4_retained_manifest *old = two_rows();
	struct reffs_v4_retained_manifest *next = two_rows();
	const uint64_t changed[] = { 2 }, duplicate[] = { 2, 2 };
	const uint64_t reversed[] = { 2, 0 }, beyond[] = { 3 };

	next->sequence++;
	next->manifest_id[0] ^= 1;
	next->rows[1].successor_phase = 2;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE,
				 duplicate, 2),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE,
				 reversed, 2),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE, beyond,
				 1),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_COMMIT, changed,
				 1),
			 -EBADMSG);
	next->high_water++;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE, changed,
				 1),
			 -EBADMSG);
	next->high_water--;
	next->rows[1].guard_writer++;
	ck_assert_int_eq(reffs_v4_retained_lifecycle_delta_validate(
				 old, next, REFFS_V4_RETAINED_FINALIZE, changed,
				 1),
			 -EBADMSG);
	free(next);
	free(old);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v4-retained-root-codec");
	TCase *cases = tcase_create("codec");
	SRunner *runner;
	int failures;

	tcase_add_test(cases, test_manifest_literal_and_roundtrip);
	tcase_add_test(cases, test_manifest_empty_and_ordered_rows);
	tcase_add_test(cases, test_manifest_refusal_preserves_outputs);
	tcase_add_test(cases, test_current_literal_and_roundtrip);
	tcase_add_test(cases, test_current_refusal_preserves_output);
	tcase_add_test(cases, test_join_matching_binding);
	tcase_add_test(cases, test_join_refuses_inode_binding_mismatch);
	tcase_add_test(cases, test_join_refuses_selector_or_manifest_mismatch);
	tcase_add_test(cases, test_join_refuses_damaged_bytes_and_bound);
	tcase_add_test(cases, test_successor_current_plan_joins_next_root);
	tcase_add_test(cases,
		       test_successor_current_plan_refusals_preserve_output);
	tcase_add_test(cases, test_write_delta_exact_overlay_and_insertion);
	tcase_add_test(cases,
		       test_write_delta_refuses_inexact_set_and_root_drift);
	tcase_add_test(cases, test_write_current_plan_requires_exact_delta);
	tcase_add_test(cases, test_lifecycle_finalize_exact_row_and_selector);
	tcase_add_test(cases,
		       test_lifecycle_commit_retains_visible_and_empty_prior);
	tcase_add_test(cases,
		       test_lifecycle_refuses_invalid_phase_and_index_set);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
