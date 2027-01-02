/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <check.h>

#include "nfs4/chunk_checksum.h"
#include "nfs4/v4_checksum_plan.h"

struct checksum_vector {
	uint32_t algorithm;
	const uint8_t *input;
	size_t input_len;
	const uint8_t *expected;
	uint32_t expected_len;
};

static const uint8_t digits[] = "123456789";
static const uint8_t abc[] = "abc";
static const uint8_t crc32_result[] = { 0xcb, 0xf4, 0x39, 0x26 };
static const uint8_t crc32c_result[] = { 0xe3, 0x06, 0x92, 0x83 };
static const uint8_t sha256_result[] = {
	0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40,
	0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17,
	0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad,
};
static const uint8_t sha512_result[] = {
	0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba, 0xcc, 0x41, 0x73,
	0x49, 0xae, 0x20, 0x41, 0x31, 0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9,
	0x7e, 0xa2, 0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a, 0x21,
	0x92, 0x99, 0x2a, 0x27, 0x4f, 0xc1, 0xa8, 0x36, 0xba, 0x3c, 0x23,
	0xa3, 0xfe, 0xeb, 0xbd, 0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8,
	0x0e, 0x2a, 0x9a, 0xc9, 0x4f, 0xa5, 0x4c, 0xa4, 0x9f,
};
static const uint8_t blake3_result[] = {
	0x64, 0x37, 0xb3, 0xac, 0x38, 0x46, 0x51, 0x33, 0xff, 0xb6, 0x3b,
	0x75, 0x27, 0x3a, 0x8d, 0xb5, 0x48, 0xc5, 0x58, 0x46, 0x5d, 0x79,
	0xdb, 0x03, 0xfd, 0x35, 0x9c, 0x6c, 0xd5, 0xbd, 0x9d, 0x85,
};

static void check_vector(const struct checksum_vector *vector)
{
	uint8_t actual[64] = { 0 };
	uint32_t actual_len = 0;

	ck_assert_int_eq(
		chunk_checksum_compute(vector->algorithm, vector->input,
				       vector->input_len, actual, &actual_len),
		0);
	ck_assert_uint_eq(actual_len, vector->expected_len);
	ck_assert_int_eq(memcmp(actual, vector->expected, actual_len), 0);
}

START_TEST(test_registered_known_answers)
{
	static const struct checksum_vector vectors[] = {
		{ CHECKSUM_ALG_CRC32, digits, sizeof(digits) - 1, crc32_result,
		  sizeof(crc32_result) },
		{ CHECKSUM_ALG_CRC32C, digits, sizeof(digits) - 1,
		  crc32c_result, sizeof(crc32c_result) },
		{ CHECKSUM_ALG_SHA256, abc, sizeof(abc) - 1, sha256_result,
		  sizeof(sha256_result) },
		{ CHECKSUM_ALG_SHA512, abc, sizeof(abc) - 1, sha512_result,
		  sizeof(sha512_result) },
		{ CHECKSUM_ALG_BLAKE3, abc, sizeof(abc) - 1, blake3_result,
		  sizeof(blake3_result) },
	};

	for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++)
		check_vector(&vectors[i]);
}
END_TEST

START_TEST(test_fletcher4_wire_value)
{
	static const uint8_t words[] = {
		1, 0, 0, 0, 2, 0, 0, 0, 3, 0, 0, 0, 4, 0, 0, 0,
	};
	static const uint8_t expected[32] = {
		0, 0, 0, 0, 0, 0, 0, 10, 0, 0, 0, 0, 0, 0, 0, 20,
		0, 0, 0, 0, 0, 0, 0, 35, 0, 0, 0, 0, 0, 0, 0, 56,
	};
	const struct checksum_vector vector = { CHECKSUM_ALG_FLETCHER4, words,
						sizeof(words), expected,
						sizeof(expected) };

	check_vector(&vector);
}
END_TEST

START_TEST(test_none_and_invalid_inputs)
{
	uint8_t value[64] = { 0 };
	uint32_t len = 99;

	ck_assert(chunk_checksum_supported(CHECKSUM_ALG_NONE));
	ck_assert_int_eq(chunk_checksum_compute(CHECKSUM_ALG_NONE, NULL, 0,
						value, &len),
			 0);
	ck_assert_uint_eq(len, 0);
	ck_assert_int_eq(chunk_checksum_compute(99, abc, sizeof(abc) - 1, value,
						&len),
			 -EOPNOTSUPP);
	ck_assert_int_eq(chunk_checksum_compute(CHECKSUM_ALG_CRC32, NULL, 1,
						value, &len),
			 -EINVAL);
	ck_assert_int_eq(chunk_checksum_compute(CHECKSUM_ALG_FLETCHER4, abc,
						sizeof(abc) - 1, value, &len),
			 -EINVAL);
}
END_TEST

START_TEST(test_pack_and_verify)
{
	checksum4 checksum = { 0 };

	ck_assert_int_eq(chunk_checksum_pack_data(&checksum,
						  CHECKSUM_ALG_SHA256, abc,
						  sizeof(abc) - 1),
			 0);
	ck_assert_uint_eq(checksum.cs_algorithm, CHECKSUM_ALG_SHA256);
	ck_assert_uint_eq(checksum.cs_value.cs_value_len, 32);
	ck_assert_int_eq(chunk_checksum_verify(&checksum, abc, sizeof(abc) - 1),
			 0);
	checksum.cs_value.cs_value_val[0] ^= 1;
	ck_assert_int_eq(chunk_checksum_verify(&checksum, abc, sizeof(abc) - 1),
			 -EBADMSG);
	checksum.cs_value.cs_value_len--;
	ck_assert_int_eq(chunk_checksum_verify(&checksum, abc, sizeof(abc) - 1),
			 -EINVAL);
	free(checksum.cs_value.cs_value_val);
}
END_TEST

/* Literal RFC 4506 words, then three raw payload bytes (no opaque length
 * word or trailing XDR pad). The value word is zero even though the
 * checksum being constructed will later have a nonzero value. */
static const uint8_t canonical_crc32_tail[] = {
	1,    2,    3,	  4,  5, 6, 7, 8, /* cohort */
	0,    0,    0,	  9, /* client */
	0,    0,    0,	  10, /* owner ID */
	0,    0,    0,	  11, /* payload ID */
	0,    0,    0,	  3, /* effective length */
	0,    0,    0,	  1, /* CRC32 */
	0,    0,    0,	  4, /* registered value length */
	0,    0,    0,	  0, /* zeroed checksum bytes */
	0xaa, 0xbb, 0xcc, /* raw payload */
};

static const uint8_t canonical_none_tail[] = {
	1,    2,    3,	  4, 5, 6,  7, 8, 0, 0, 0, 9, 0, 0,
	0,    10,   0,	  0, 0, 11, 0, 0, 0, 3, 0, 0, 0, 0, /* NONE */
	0,    0,    0,	  0, /* empty value */
	0xaa, 0xbb, 0xcc,
};

START_TEST(test_canonical_request_and_generation_bytes)
{
	static const uint8_t payload[] = { 0xaa, 0xbb, 0xcc };
	static const uint8_t unchecked_prefix[] = { 0, 0, 0, 0 };
	static const uint8_t checked_prefix[] = {
		0, 0, 0, 1, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
	};
	static const uint8_t stored_prefix[] = {
		0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0,
	};
	static const uint8_t response_prefix[] = {
		0x99, 0xaa, 0xbb, 0xcd, 0xdd, 0xee, 0xff, 0,
	};
	chunk_owner4 owner = {
		.co_cohort_id = UINT64_C(0x0102030405060708),
		.co_client_id = 9,
		.co_id = 10,
	};
	write_chunk_guard4 request = { .cwg_check = FALSE };
	chunk_guard4 stored = { .cg_gen_id = 0x99aabbcc,
				.cg_client_id = 0xddeeff00 };
	chunk_guard4 response = stored;
	uint8_t out[128];
	size_t len;

	ck_assert_int_eq(chunk_checksum_request_input(CHECKSUM_ALG_CRC32,
						      &request, &owner, 11,
						      payload, sizeof(payload),
						      out, sizeof(out), &len),
			 0);
	ck_assert_uint_eq(len, sizeof(unchecked_prefix) +
				       sizeof(canonical_crc32_tail));
	ck_assert_int_eq(
		memcmp(out, unchecked_prefix, sizeof(unchecked_prefix)), 0);
	ck_assert_int_eq(memcmp(out + sizeof(unchecked_prefix),
				canonical_crc32_tail,
				sizeof(canonical_crc32_tail)),
			 0);

	request.cwg_check = TRUE;
	request.write_chunk_guard4_u.cwg_guard.cg_gen_id = 0x11223344;
	request.write_chunk_guard4_u.cwg_guard.cg_client_id = 0x55667788;
	ck_assert_int_eq(chunk_checksum_request_input(CHECKSUM_ALG_CRC32,
						      &request, &owner, 11,
						      payload, sizeof(payload),
						      out, sizeof(out), &len),
			 0);
	ck_assert_uint_eq(len, sizeof(checked_prefix) +
				       sizeof(canonical_crc32_tail));
	ck_assert_int_eq(memcmp(out, checked_prefix, sizeof(checked_prefix)),
			 0);
	ck_assert_int_eq(memcmp(out + sizeof(checked_prefix),
				canonical_crc32_tail,
				sizeof(canonical_crc32_tail)),
			 0);

	ck_assert_int_eq(chunk_checksum_generation_input(
				 CHECKSUM_ALG_CRC32, &stored, &owner, 11,
				 payload, sizeof(payload), out, sizeof(out),
				 &len),
			 0);
	ck_assert_uint_eq(len,
			  sizeof(stored_prefix) + sizeof(canonical_crc32_tail));
	ck_assert_int_eq(memcmp(out, stored_prefix, sizeof(stored_prefix)), 0);
	ck_assert_int_eq(memcmp(out + sizeof(stored_prefix),
				canonical_crc32_tail,
				sizeof(canonical_crc32_tail)),
			 0);

	/* The response's current CAS guard is a different covered value. */
	response.cg_gen_id++;
	ck_assert_int_eq(chunk_checksum_generation_input(
				 CHECKSUM_ALG_CRC32, &response, &owner, 11,
				 payload, sizeof(payload), out, sizeof(out),
				 &len),
			 0);
	ck_assert_int_eq(memcmp(out, response_prefix, sizeof(response_prefix)),
			 0);
	ck_assert_int_eq(memcmp(out + sizeof(response_prefix),
				canonical_crc32_tail,
				sizeof(canonical_crc32_tail)),
			 0);

	request.cwg_check = FALSE;
	ck_assert_int_eq(chunk_checksum_request_input(CHECKSUM_ALG_NONE,
						      &request, &owner, 11,
						      payload, sizeof(payload),
						      out, sizeof(out), &len),
			 0);
	ck_assert_uint_eq(len, sizeof(unchecked_prefix) +
				       sizeof(canonical_none_tail));
	ck_assert_int_eq(
		memcmp(out, unchecked_prefix, sizeof(unchecked_prefix)), 0);
	ck_assert_int_eq(memcmp(out + sizeof(unchecked_prefix),
				canonical_none_tail,
				sizeof(canonical_none_tail)),
			 0);

	/* The caller may reuse its payload buffer for the complete input. */
	memcpy(out, payload, sizeof(payload));
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_CRC32, &request, &owner, 11, out,
				 sizeof(payload), out, sizeof(out), &len),
			 0);
	ck_assert_uint_eq(len, sizeof(unchecked_prefix) +
				       sizeof(canonical_crc32_tail));
	ck_assert_int_eq(
		memcmp(out, unchecked_prefix, sizeof(unchecked_prefix)), 0);
	ck_assert_int_eq(memcmp(out + sizeof(unchecked_prefix),
				canonical_crc32_tail,
				sizeof(canonical_crc32_tail)),
			 0);
}
END_TEST

START_TEST(test_canonical_input_refusal_keeps_output)
{
	static const uint8_t payload[] = { 0xaa, 0xbb, 0xcc };
	chunk_owner4 owner = { .co_client_id = 9 };
	write_chunk_guard4 guard = { .cwg_check = FALSE };
	uint8_t out[128];
	size_t len = 99;

	memset(out, 0x5a, sizeof(out));
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_CRC32, &guard, &owner, 11,
				 payload, sizeof(payload), out, 42, &len),
			 -ENOSPC);
	ck_assert_uint_eq(len, 0);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0x5a);
	guard.cwg_check = 2;
	ck_assert_int_eq(chunk_checksum_request_input(CHECKSUM_ALG_CRC32,
						      &guard, &owner, 11,
						      payload, sizeof(payload),
						      out, sizeof(out), &len),
			 -EINVAL);
	ck_assert_uint_eq(len, 0);
	guard.cwg_check = FALSE;
	ck_assert_int_eq(chunk_checksum_request_input(99, &guard, &owner, 11,
						      payload, sizeof(payload),
						      out, sizeof(out), &len),
			 -EINVAL);
	ck_assert_uint_eq(len, 0);
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_CRC32, &guard, &owner, 11,
				 payload, CHUNK_MAX_PAYLOAD_BYTES + 1, out,
				 sizeof(out), &len),
			 -EINVAL);
	ck_assert_uint_eq(len, 0);
	for (size_t i = 0; i < sizeof(out); i++)
		ck_assert_uint_eq(out[i], 0x5a);
}
END_TEST

START_TEST(test_canonical_digest_known_answers)
{
	/* Independently calculated from literal RFC 4506 header words and
	 * raw aa bb cc payload with Python zlib/hashlib and a bitwise
	 * CRC32C/Fletcher4 reference. No production helper supplies these
	 * expected values. */
	static const uint8_t payload[] = { 0xaa, 0xbb, 0xcc };
	static const uint8_t fletcher_payload[] = { 0xaa, 0xbb, 0xcc, 0 };
	static const uint8_t crc32_request[] = { 0xa9, 0xe4, 0xf7, 0xbc };
	static const uint8_t crc32_response[] = { 0xa1, 0x6e, 0xa7, 0x31 };
	static const uint8_t crc32c_request[] = { 0x15, 0xf6, 0x5c, 0x57 };
	static const uint8_t fletcher4_request[] = {
		0, 0, 0, 0,    0x51, 0xd6, 0xc3, 0xb0,
		0, 0, 0, 3,    0xf8, 0x70, 0x3e, 0x0b,
		0, 0, 0, 0x1b, 0xc3, 0x54, 0x20, 0xeb,
		0, 0, 0, 0x8e, 0xa5, 0x92, 0x81, 0x63,
	};
	static const uint8_t sha256_request[] = {
		0xfe, 0x1a, 0x53, 0xb3, 0xdd, 0x07, 0x3b, 0xe7,
		0xb4, 0x96, 0x0d, 0x69, 0xa9, 0xf2, 0x7f, 0x44,
		0xe0, 0x63, 0x75, 0x69, 0x16, 0x79, 0xd7, 0x52,
		0x52, 0xfc, 0x0b, 0x28, 0xbe, 0x57, 0x43, 0x15,
	};
	static const uint8_t sha512_checked[] = {
		0xf7, 0xe9, 0xd0, 0xa7, 0x2d, 0x1a, 0x2d, 0xae, 0x68, 0x70,
		0x46, 0x36, 0xe3, 0x77, 0xdd, 0x12, 0x26, 0xd0, 0x04, 0x42,
		0xf6, 0xd4, 0x07, 0x3a, 0x19, 0xd7, 0xb0, 0x0e, 0xa0, 0xc5,
		0x78, 0x58, 0x2d, 0x91, 0xec, 0x3b, 0x1c, 0xdd, 0xa8, 0xd4,
		0x08, 0x07, 0xf6, 0x8b, 0x53, 0xfc, 0x31, 0xcc, 0x1b, 0xeb,
		0x4b, 0xf0, 0x06, 0xef, 0x89, 0x56, 0x56, 0x5f, 0xa1, 0x4a,
		0xa8, 0x3c, 0x89, 0x5f,
	};
	static const struct {
		uint32_t algorithm;
		const uint8_t *expected;
		size_t expected_len;
	} vectors[] = {
		{ CHECKSUM_ALG_CRC32, crc32_request, sizeof(crc32_request) },
		{ CHECKSUM_ALG_CRC32C, crc32c_request, sizeof(crc32c_request) },
		{ CHECKSUM_ALG_FLETCHER4, fletcher4_request,
		  sizeof(fletcher4_request) },
		{ CHECKSUM_ALG_SHA256, sha256_request, sizeof(sha256_request) },
	};
	chunk_owner4 owner = {
		.co_cohort_id = UINT64_C(0x0102030405060708),
		.co_client_id = 9,
		.co_id = 10,
	};
	write_chunk_guard4 request = { .cwg_check = FALSE };
	chunk_guard4 response = { .cg_gen_id = 0x99aabbcd,
				  .cg_client_id = 0xddeeff00 };
	uint8_t input[128], actual[64];
	size_t input_len;
	uint32_t actual_len;

	for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
		const uint8_t *vector_payload =
			vectors[i].algorithm == CHECKSUM_ALG_FLETCHER4 ?
				fletcher_payload :
				payload;
		size_t vector_len = vectors[i].algorithm ==
						    CHECKSUM_ALG_FLETCHER4 ?
					    sizeof(fletcher_payload) :
					    sizeof(payload);

		ck_assert_int_eq(chunk_checksum_request_input(
					 vectors[i].algorithm, &request, &owner,
					 11, vector_payload, vector_len, input,
					 sizeof(input), &input_len),
				 0);
		ck_assert_uint_eq(
			input_len,
			vectors[i].algorithm == CHECKSUM_ALG_CRC32 ||
					vectors[i].algorithm ==
						CHECKSUM_ALG_CRC32C ?
				43 :
			vectors[i].algorithm == CHECKSUM_ALG_FLETCHER4 ? 72 :
									 71);
		ck_assert_int_eq(chunk_checksum_compute_canonical(
					 vectors[i].algorithm, input, input_len,
					 actual, &actual_len),
				 0);
		ck_assert_uint_eq(actual_len, vectors[i].expected_len);
		ck_assert_int_eq(memcmp(actual, vectors[i].expected,
					vectors[i].expected_len),
				 0);
		memset(actual, 0, sizeof(actual));
		ck_assert_int_eq(chunk_checksum_request_digest(
					 vectors[i].algorithm, &request, &owner,
					 11, vector_payload, vector_len, actual,
					 &actual_len),
				 0);
		ck_assert_uint_eq(actual_len, vectors[i].expected_len);
		ck_assert_int_eq(memcmp(actual, vectors[i].expected,
					vectors[i].expected_len),
				 0);
	}
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_FLETCHER4, &request, &owner, 11,
				 payload, sizeof(payload), input, sizeof(input),
				 &input_len),
			 0);
	ck_assert_uint_eq(input_len, 71);
	ck_assert_int_eq(chunk_checksum_compute_canonical(
				 CHECKSUM_ALG_FLETCHER4, input, input_len,
				 actual, &actual_len),
			 -EINVAL);
	ck_assert_int_eq(chunk_checksum_compute(CHECKSUM_ALG_FLETCHER4, input,
						input_len, actual, &actual_len),
			 -EINVAL);
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_FLETCHER4, &request, &owner, 11,
				 payload, sizeof(payload), actual, &actual_len),
			 -EINVAL);

	ck_assert_int_eq(chunk_checksum_generation_input(
				 CHECKSUM_ALG_CRC32, &response, &owner, 11,
				 payload, sizeof(payload), input, sizeof(input),
				 &input_len),
			 0);
	ck_assert_uint_eq(input_len, 47);
	ck_assert_int_eq(chunk_checksum_compute_canonical(CHECKSUM_ALG_CRC32,
							  input, input_len,
							  actual, &actual_len),
			 0);
	ck_assert_uint_eq(actual_len, sizeof(crc32_response));
	ck_assert_int_eq(memcmp(actual, crc32_response, sizeof(crc32_response)),
			 0);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &response, &owner, 11,
				 payload, sizeof(payload), actual, &actual_len),
			 0);
	ck_assert_int_eq(memcmp(actual, crc32_response, sizeof(crc32_response)),
			 0);

	request.cwg_check = TRUE;
	request.write_chunk_guard4_u.cwg_guard.cg_gen_id = 0x11223344;
	request.write_chunk_guard4_u.cwg_guard.cg_client_id = 0x55667788;
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_SHA512, &request, &owner, 11,
				 payload, sizeof(payload), input, sizeof(input),
				 &input_len),
			 0);
	ck_assert_uint_eq(input_len, 111);
	ck_assert_int_eq(chunk_checksum_compute_canonical(CHECKSUM_ALG_SHA512,
							  input, input_len,
							  actual, &actual_len),
			 0);
	ck_assert_uint_eq(actual_len, sizeof(sha512_checked));
	ck_assert_int_eq(memcmp(actual, sha512_checked, sizeof(sha512_checked)),
			 0);
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_SHA512, &request, &owner, 11,
				 payload, sizeof(payload), actual, &actual_len),
			 0);
	ck_assert_int_eq(memcmp(actual, sha512_checked, sizeof(sha512_checked)),
			 0);

	request.cwg_check = FALSE;
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_NONE, &request, &owner, 11,
				 payload, sizeof(payload), input, sizeof(input),
				 &input_len),
			 0);
	ck_assert_int_eq(chunk_checksum_compute_canonical(CHECKSUM_ALG_NONE,
							  input, input_len,
							  NULL, &actual_len),
			 0);
	ck_assert_uint_eq(actual_len, 0);
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_NONE, &request, &owner, 11,
				 payload, sizeof(payload), NULL, &actual_len),
			 0);
	ck_assert_uint_eq(actual_len, 0);
}
END_TEST

START_TEST(test_canonical_verify_uses_covered_fields)
{
	/* Independent RFC 4506/zlib vectors from the known-answer test. */
	static const uint8_t payload[] = { 0xaa, 0xbb, 0xcc };
	static const uint8_t request_value[] = { 0xa9, 0xe4, 0xf7, 0xbc };
	static const uint8_t generation_value[] = { 0xa1, 0x6e, 0xa7, 0x31 };
	uint8_t changed_payload[] = { 0xab, 0xbb, 0xcc };
	chunk_owner4 owner = {
		.co_cohort_id = UINT64_C(0x0102030405060708),
		.co_client_id = 9,
		.co_id = 10,
	};
	write_chunk_guard4 request = { .cwg_check = FALSE };
	chunk_guard4 generation = { .cg_gen_id = 0x99aabbcd,
				    .cg_client_id = 0xddeeff00 };
	checksum4 checksum = {
		.cs_algorithm = CHECKSUM_ALG_CRC32,
		.cs_value = { .cs_value_len = sizeof(request_value),
			      .cs_value_val = (char *)request_value },
	};

	ck_assert_int_eq(chunk_checksum_request_verify(&checksum, &request,
						       &owner, 11, payload,
						       sizeof(payload)),
			 0);
	ck_assert_int_eq(chunk_checksum_request_verify(
				 &checksum, &request, &owner, 11,
				 changed_payload, sizeof(changed_payload)),
			 -EBADMSG);
	owner.co_id++;
	ck_assert_int_eq(chunk_checksum_request_verify(&checksum, &request,
						       &owner, 11, payload,
						       sizeof(payload)),
			 -EBADMSG);
	owner.co_id--;
	request.cwg_check = TRUE;
	ck_assert_int_eq(chunk_checksum_request_verify(&checksum, &request,
						       &owner, 11, payload,
						       sizeof(payload)),
			 -EBADMSG);
	request.cwg_check = FALSE;

	checksum.cs_value.cs_value_val = (char *)generation_value;
	ck_assert_int_eq(
		chunk_checksum_generation_verify(&checksum, &generation, &owner,
						 11, payload, sizeof(payload)),
		0);
	generation.cg_gen_id++;
	ck_assert_int_eq(
		chunk_checksum_generation_verify(&checksum, &generation, &owner,
						 11, payload, sizeof(payload)),
		-EBADMSG);
	generation.cg_gen_id--;
	checksum.cs_value.cs_value_len--;
	ck_assert_int_eq(
		chunk_checksum_generation_verify(&checksum, &generation, &owner,
						 11, payload, sizeof(payload)),
		-EINVAL);
	checksum.cs_value.cs_value_len++;
	checksum.cs_value.cs_value_val = NULL;
	ck_assert_int_eq(
		chunk_checksum_generation_verify(&checksum, &generation, &owner,
						 11, payload, sizeof(payload)),
		-EINVAL);
	checksum.cs_algorithm = UINT32_MAX;
	ck_assert_int_eq(
		chunk_checksum_generation_verify(&checksum, &generation, &owner,
						 11, payload, sizeof(payload)),
		-EINVAL);
	checksum.cs_algorithm = CHECKSUM_ALG_NONE;
	checksum.cs_value.cs_value_len = 0;
	ck_assert_int_eq(
		chunk_checksum_generation_verify(&checksum, &generation, &owner,
						 11, payload, sizeof(payload)),
		0);
}
END_TEST

START_TEST(test_canonical_decoded_entry_binding)
{
	/* Independent XDR/zlib vectors for a full and partial request entry. */
	static const uint8_t first_crc[] = { 0xa9, 0xe4, 0xf7, 0xbc };
	static const uint8_t second_crc[] = { 0x75, 0xbb, 0xae, 0x3a };
	static const uint8_t response_crc[] = { 0xa1, 0x6e, 0xa7, 0x31 };
	static const uint8_t hole_crc[] = { 0xae, 0xc6, 0xa7, 0x13 };
	uint8_t payload[] = { 0xaa, 0xbb, 0xcc, 0xaa, 0xbb };
	uint8_t zeros[8] = { 0 }, changed_crc[4];
	uint32_t ids[] = { 10, 11 }, changed_len;
	checksum4 checksums[] = {
		{ .cs_algorithm = CHECKSUM_ALG_CRC32,
		  .cs_value = { .cs_value_len = sizeof(first_crc),
				.cs_value_val = (char *)first_crc } },
		{ .cs_algorithm = CHECKSUM_ALG_CRC32,
		  .cs_value = { .cs_value_len = sizeof(second_crc),
				.cs_value_val = (char *)second_crc } },
	};
	CHUNK_WRITE4args write = {
		.cwa_cohort_id = UINT64_C(0x0102030405060708),
		.cwa_client_id = 9,
		.cwa_co_ids = { .cwa_co_ids_len = 2, .cwa_co_ids_val = ids },
		.cwa_payload_id = 11,
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = 3,
		.cwa_checksums = { .cwa_checksums_len = 2,
				   .cwa_checksums_val = checksums },
		.cwa_chunks = { .cwa_chunks_len = sizeof(payload),
				.cwa_chunks_val = (char *)payload },
	};
	CHUNK_WRITE_REPAIR4args repair = {
		.cwra_cohort_id = UINT64_C(0x0102030405060708),
		.cwra_client_id = 9,
		.cwra_co_ids = { .cwra_co_ids_len = 2, .cwra_co_ids_val = ids },
		.cwra_payload_id = 11,
		.cwra_chunk_size = 3,
		.cwra_checksums = { .cwra_checksums_len = 2,
				    .cwra_checksums_val = checksums },
		.cwra_chunks = { .cwra_chunks_len = sizeof(payload),
				 .cwra_chunks_val = (char *)payload },
	};
	read_chunk4 read = {
		.cr_checksum = { .cs_algorithm = CHECKSUM_ALG_CRC32,
				 .cs_value = { .cs_value_len =
						       sizeof(response_crc),
					       .cs_value_val =
						       (char *)response_crc } },
		.cr_effective_len = 3,
		.cr_owner = { .co_cohort_id = UINT64_C(0x0102030405060708),
			      .co_client_id = 9,
			      .co_id = 10 },
		.cr_guard = { .cg_gen_id = 0x99aabbcd,
			      .cg_client_id = 0xddeeff00 },
		.cr_payload_id = 11,
		.cr_status = NFS4_OK,
		.cr_chunk = { .cr_chunk_len = 3,
			      .cr_chunk_val = (char *)payload },
	};

	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 0), 0);
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 1), 0);
	ck_assert_int_eq(chunk_checksum_repair_entry_verify(&repair, 1), 0);
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 2), -EINVAL);
	ids[1]++;
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 1),
			 -EBADMSG);
	ids[1] = ids[0];
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 1), -EINVAL);
	ids[1] = 11;
	write.cwa_guard.cwg_check = TRUE;
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 0),
			 -EBADMSG);
	write.cwa_guard.cwg_check = FALSE;
	payload[3]++;
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 1),
			 -EBADMSG);
	payload[3]--;
	write.cwa_checksums.cwa_checksums_len = 1;
	ck_assert_int_eq(chunk_checksum_write_entry_verify(&write, 0), -EINVAL);
	write.cwa_checksums.cwa_checksums_len = 2;
	repair.cwra_payload_id++;
	ck_assert_int_eq(chunk_checksum_repair_entry_verify(&repair, 1),
			 -EBADMSG);

	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 3), 0);
	read.cr_guard.cg_gen_id++;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 3), -EBADMSG);
	read.cr_guard.cg_gen_id--;
	read.cr_chunk.cr_chunk_len++;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 4), -EINVAL);
	read.cr_chunk.cr_chunk_len--;
	read.cr_status = NFS4ERR_IO;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, 3), -EINVAL);

	read = (read_chunk4){
		.cr_checksum = { .cs_algorithm = CHECKSUM_ALG_CRC32,
				 .cs_value = { .cs_value_len = sizeof(hole_crc),
					       .cs_value_val =
						       (char *)hole_crc } },
		.cr_status = NFS4ERR_NOENT,
		.cr_effective_len = sizeof(zeros),
		.cr_chunk = { .cr_chunk_len = sizeof(zeros),
			      .cr_chunk_val = (char *)zeros },
	};
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, sizeof(zeros)),
			 0);
	zeros[0] = 1;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, sizeof(zeros)),
			 -EBADMSG);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &read.cr_guard,
				 &read.cr_owner, read.cr_payload_id, zeros,
				 sizeof(zeros), changed_crc, &changed_len),
			 0);
	read.cr_checksum.cs_value.cs_value_val = (char *)changed_crc;
	ck_assert_int_eq(chunk_checksum_read_entry_verify(&read, sizeof(zeros)),
			 -EINVAL);
	ck_assert_uint_eq(payload[0], 0xaa);
}
END_TEST

START_TEST(test_canonical_streaming_equivalence_and_refusal)
{
	static const uint32_t algorithms[] = {
		CHECKSUM_ALG_NONE,   CHECKSUM_ALG_CRC32,
		CHECKSUM_ALG_CRC32C, CHECKSUM_ALG_FLETCHER4,
		CHECKSUM_ALG_SHA256, CHECKSUM_ALG_SHA512,
		CHECKSUM_ALG_BLAKE3,
	};
	chunk_owner4 owner = { .co_cohort_id = 19,
			       .co_client_id = 23,
			       .co_id = 29 };
	write_chunk_guard4 request = { .cwg_check = TRUE };
	chunk_guard4 generation = { .cg_gen_id = 31, .cg_client_id = 37 };
	uint8_t payload[4096], input[sizeof(payload) + 128];
	uint8_t expected[64], streamed[64];
	size_t input_len;
	uint32_t expected_len, streamed_len;

	request.write_chunk_guard4_u.cwg_guard.cg_gen_id = 41;
	request.write_chunk_guard4_u.cwg_guard.cg_client_id = 43;
	for (size_t i = 0; i < sizeof(payload); i++)
		payload[i] = (uint8_t)(i * 17 + 3);
	for (size_t i = 0; i < sizeof(algorithms) / sizeof(algorithms[0]);
	     i++) {
		for (int form = 0; form < 2; form++) {
			int rc = form ? chunk_checksum_generation_input(
						algorithms[i], &generation,
						&owner, 47, payload,
						sizeof(payload), input,
						sizeof(input), &input_len) :
					chunk_checksum_request_input(
						algorithms[i], &request, &owner,
						47, payload, sizeof(payload),
						input, sizeof(input),
						&input_len);

			ck_assert_int_eq(rc, 0);
			ck_assert_int_eq(chunk_checksum_compute_canonical(
						 algorithms[i], input,
						 input_len, expected,
						 &expected_len),
					 0);
			rc = form ? chunk_checksum_generation_digest(
					    algorithms[i], &generation, &owner,
					    47, payload, sizeof(payload),
					    streamed, &streamed_len) :
				    chunk_checksum_request_digest(
					    algorithms[i], &request, &owner, 47,
					    payload, sizeof(payload), streamed,
					    &streamed_len);
			ck_assert_int_eq(rc, 0);
			ck_assert_uint_eq(streamed_len, expected_len);
			ck_assert_int_eq(
				memcmp(streamed, expected, expected_len), 0);
		}
	}
	ck_assert_int_eq(chunk_checksum_request_input(
				 CHECKSUM_ALG_CRC32, &request, &owner, 47, NULL,
				 0, input, sizeof(input), &input_len),
			 0);
	ck_assert_int_eq(chunk_checksum_compute_canonical(
				 CHECKSUM_ALG_CRC32, input, input_len, expected,
				 &expected_len),
			 0);
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_CRC32, &request, &owner, 47, NULL,
				 0, streamed, &streamed_len),
			 0);
	ck_assert_uint_eq(streamed_len, expected_len);
	ck_assert_int_eq(memcmp(streamed, expected, expected_len), 0);
	memset(streamed, 0x5a, sizeof(streamed));
	streamed_len = 99;
	ck_assert_int_eq(chunk_checksum_request_digest(CHECKSUM_ALG_CRC32,
						       &request, NULL, 47,
						       payload, sizeof(payload),
						       streamed, &streamed_len),
			 -EINVAL);
	ck_assert_uint_eq(streamed_len, 99);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_SHA256, &generation, &owner, 47,
				 NULL, 1, streamed, &streamed_len),
			 -EINVAL);
	ck_assert_uint_eq(streamed_len, 99);
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_CRC32, &request, &owner, 47,
				 payload, CHUNK_MAX_PAYLOAD_BYTES + 1, streamed,
				 &streamed_len),
			 -EINVAL);
	ck_assert_uint_eq(streamed_len, 99);
	for (size_t i = 0; i < sizeof(streamed); i++)
		ck_assert_uint_eq(streamed[i], 0x5a);
}
END_TEST

static void check_hex_bytes(const uint8_t *data, size_t len,
			    const char *expected)
{
	static const char digits[] = "0123456789abcdef";
	char actual[257];

	ck_assert_uint_le(len, (sizeof(actual) - 1) / 2);
	for (size_t i = 0; i < len; i++) {
		actual[2 * i] = digits[data[i] >> 4];
		actual[2 * i + 1] = digits[data[i] & 15];
	}
	actual[2 * len] = '\0';
	ck_assert_str_eq(actual, expected);
}

START_TEST(test_canonical_stored_and_noent_corpus_vectors)
{
	/* Literal values from the independent Python corpus at 9c15b7ec.
	 * The stored generation and the synthetic hole have different
	 * covered metadata despite sharing the generation-header shape. */
	static const uint8_t payload[] = { 0xaa, 0xbb, 0xcc };
	static const uint8_t zero_payload[3] = { 0 };
	chunk_owner4 owner = {
		.co_cohort_id = UINT64_C(0x0102030405060708),
		.co_client_id = 9,
		.co_id = 10,
	};
	chunk_owner4 zero_owner = { 0 };
	chunk_guard4 stored = { .cg_gen_id = 0x99aabbcc,
				.cg_client_id = 0xddeeff00 };
	chunk_guard4 zero_guard = { 0 };
	uint8_t input[128], value[64];
	size_t input_len;
	uint32_t value_len;

	ck_assert_int_eq(chunk_checksum_generation_input(
				 CHECKSUM_ALG_SHA256, &stored, &owner, 11,
				 payload, sizeof(payload), input, sizeof(input),
				 &input_len),
			 0);
	ck_assert_uint_eq(input_len, 75);
	check_hex_bytes(
		input, input_len,
		"99aabbccddeeff000102030405060708000000090000000a0000000b"
		"00000003000000040000002000000000000000000000000000000000"
		"00000000000000000000000000000000aabbcc");
	ck_assert_int_eq(chunk_checksum_compute_canonical(CHECKSUM_ALG_SHA256,
							  input, input_len,
							  value, &value_len),
			 0);
	ck_assert_uint_eq(value_len, 32);
	check_hex_bytes(value, value_len,
			"bc1548c53744cd537702d9f7925fb935"
			"42b98619284f3b07164f38ca889da7f5");
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_SHA256, &stored, &owner, 11,
				 payload, sizeof(payload), value, &value_len),
			 0);
	check_hex_bytes(value, value_len,
			"bc1548c53744cd537702d9f7925fb935"
			"42b98619284f3b07164f38ca889da7f5");

	ck_assert_int_eq(chunk_checksum_generation_input(
				 CHECKSUM_ALG_CRC32, &zero_guard, &zero_owner,
				 0, zero_payload, sizeof(zero_payload), input,
				 sizeof(input), &input_len),
			 0);
	ck_assert_uint_eq(input_len, 47);
	check_hex_bytes(input, input_len,
			"000000000000000000000000000000000000000000000000"
			"0000000000000003000000010000000400000000000000");
	ck_assert_int_eq(chunk_checksum_compute_canonical(CHECKSUM_ALG_CRC32,
							  input, input_len,
							  value, &value_len),
			 0);
	ck_assert_uint_eq(value_len, 4);
	check_hex_bytes(value, value_len, "d3fe5d12");
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &zero_guard, &zero_owner,
				 0, zero_payload, sizeof(zero_payload), value,
				 &value_len),
			 0);
	check_hex_bytes(value, value_len, "d3fe5d12");
}
END_TEST

static void plan_fixture(CHUNK_WRITE4args *args, checksum4 checksums[3],
			 uint8_t values[3][4], uint32_t ids[3], char payload[7])
{
	*args = (CHUNK_WRITE4args){
		.cwa_cohort_id = 17,
		.cwa_client_id = 23,
		.cwa_co_ids = { .cwa_co_ids_len = 3, .cwa_co_ids_val = ids },
		.cwa_payload_id = 31,
		.cwa_guard = { .cwg_check = FALSE },
		.cwa_chunk_size = 3,
		.cwa_checksums = { .cwa_checksums_len = 3,
				   .cwa_checksums_val = checksums },
		.cwa_chunks = { .cwa_chunks_len = 7,
				.cwa_chunks_val = payload },
	};
	for (uint32_t i = 0; i < 3; i++) {
		chunk_owner4 owner = {
			.co_cohort_id = 17,
			.co_client_id = 23,
			.co_id = ids[i],
		};
		uint32_t len = i == 2 ? 1 : 3;
		uint32_t value_len = 0;

		ck_assert_int_eq(chunk_checksum_request_digest(
					 CHECKSUM_ALG_CRC32, &args->cwa_guard,
					 &owner, 31,
					 (const uint8_t *)payload + i * 3, len,
					 values[i], &value_len),
				 0);
		ck_assert_uint_eq(value_len, 4);
		checksums[i] = (checksum4){
			.cs_algorithm = CHECKSUM_ALG_CRC32,
			.cs_value = { .cs_value_len = 4,
				      .cs_value_val = (char *)values[i] },
		};
	}
}

START_TEST(test_v4_request_checksum_plan_multichunk)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4];
	checksum4 checksums[3];
	CHUNK_WRITE4args args;
	struct reffs_v4_request_checksum entries[3];
	size_t count = 99;

	plan_fixture(&args, checksums, values, ids, payload);
	args.cwa_checksums.cwa_checksums_len = 0;
	args.cwa_checksums.cwa_checksums_val = NULL;
	ck_assert_int_eq(reffs_v4_checksum_plan_request(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 0);
	ck_assert_uint_eq(count, 3);
	for (uint32_t i = 0; i < 3; i++) {
		ck_assert_uint_eq(entries[i].algorithm, CHECKSUM_ALG_CRC32);
		ck_assert_uint_eq(entries[i].value_len, 4);
		ck_assert_int_eq(memcmp(entries[i].value, values[i], 4), 0);
	}
	args.cwa_guard.cwg_check = TRUE;
	args.cwa_guard.write_chunk_guard4_u.cwg_guard = (chunk_guard4){
		.cg_gen_id = 7,
		.cg_client_id = 23,
	};
	ck_assert_int_eq(reffs_v4_checksum_plan_request(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 0);
	ck_assert_int_ne(memcmp(entries[0].value, values[0], 4), 0);
}
END_TEST

START_TEST(test_v4_request_checksum_plan_refusal_and_empty)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4];
	checksum4 checksums[3];
	CHUNK_WRITE4args args;
	struct reffs_v4_request_checksum entries[3], before[3];
	size_t count = 99;

	plan_fixture(&args, checksums, values, ids, payload);
	args.cwa_checksums.cwa_checksums_len = 0;
	args.cwa_checksums.cwa_checksums_val = NULL;
	memset(entries, 0xa5, sizeof(entries));
	memcpy(before, entries, sizeof(before));
	/* The first word is valid; the short tail is not Fletcher4-aligned. */
	args.cwa_chunk_size = 4;
	args.cwa_co_ids.cwa_co_ids_len = 2;
	ck_assert_int_eq(reffs_v4_checksum_plan_request(&args,
							CHECKSUM_ALG_FLETCHER4,
							entries, 3, &count),
			 -EINVAL);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_uint_eq(count, 99);
	args.cwa_chunk_size = 3;
	args.cwa_co_ids.cwa_co_ids_len = 3;
	ids[1] = ids[0];
	ck_assert_int_eq(reffs_v4_checksum_plan_request(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 -EINVAL);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_uint_eq(count, 99);
	ids[1] = 42;
	args.cwa_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_request(
				 &args, CHECKSUM_ALG_CRC32, entries, 3, &count),
			 -EINVAL);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_uint_eq(count, 99);
	args.cwa_chunk_size = 3;
	args.cwa_chunks.cwa_chunks_len = 0;
	args.cwa_chunks.cwa_chunks_val = NULL;
	args.cwa_co_ids.cwa_co_ids_len = 0;
	args.cwa_co_ids.cwa_co_ids_val = NULL;
	ck_assert_int_eq(reffs_v4_checksum_plan_request(
				 &args, CHECKSUM_ALG_CRC32, NULL, 0, &count),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_mem_eq(entries, before, sizeof(entries));
}
END_TEST

START_TEST(test_v4_repair_request_checksum_plan)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4], expected[64];
	checksum4 checksums[3];
	CHUNK_WRITE4args write;
	CHUNK_WRITE_REPAIR4args repair;
	struct reffs_v4_request_checksum ordinary[3], planned[3], saved[3];
	chunk_owner4 owner = {
		.co_cohort_id = 17,
		.co_client_id = 23,
		.co_id = 41,
	};
	write_chunk_guard4 unchecked = { .cwg_check = FALSE };
	uint32_t expected_len = 0;
	size_t count = 99;

	plan_fixture(&write, checksums, values, ids, payload);
	write.cwa_checksums.cwa_checksums_len = 0;
	write.cwa_checksums.cwa_checksums_val = NULL;
	repair = (CHUNK_WRITE_REPAIR4args){
		.cwra_offset = write.cwa_offset,
		.cwra_stable = write.cwa_stable,
		.cwra_cohort_id = write.cwa_cohort_id,
		.cwra_client_id = write.cwa_client_id,
		.cwra_co_ids = { .cwra_co_ids_len = 3, .cwra_co_ids_val = ids },
		.cwra_payload_id = write.cwa_payload_id,
		.cwra_chunk_size = write.cwa_chunk_size,
		.cwra_chunks = { .cwra_chunks_len = sizeof(payload),
				 .cwra_chunks_val = payload },
	};
	ck_assert_int_eq(reffs_v4_checksum_plan_request(&write,
							CHECKSUM_ALG_CRC32C,
							ordinary, 3, &count),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_int_eq(reffs_v4_checksum_plan_repair_request(
				 &repair, CHECKSUM_ALG_CRC32C, planned, 3,
				 &count),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_mem_eq(ordinary, planned, sizeof(planned));
	ck_assert_int_eq(chunk_checksum_request_digest(
				 CHECKSUM_ALG_CRC32C, &unchecked, &owner, 31,
				 (const uint8_t *)payload, 3, expected,
				 &expected_len),
			 0);
	ck_assert_uint_eq(expected_len, 4);
	ck_assert_mem_eq(planned[0].value, expected, expected_len);
	write.cwa_guard.cwg_check = TRUE;
	write.cwa_guard.write_chunk_guard4_u.cwg_guard = (chunk_guard4){
		.cg_gen_id = 7,
		.cg_client_id = 23,
	};
	ck_assert_int_eq(reffs_v4_checksum_plan_request(&write,
							CHECKSUM_ALG_CRC32C,
							ordinary, 3, &count),
			 0);
	ck_assert_int_ne(memcmp(ordinary[0].value, planned[0].value, 4), 0);
	memcpy(saved, planned, sizeof(saved));
	repair.cwra_chunk_size = 0;
	ck_assert_int_eq(reffs_v4_checksum_plan_repair_request(
				 &repair, CHECKSUM_ALG_CRC32C, planned, 3,
				 &count),
			 -EINVAL);
	ck_assert_mem_eq(saved, planned, sizeof(planned));
	ck_assert_uint_eq(count, 3);
	repair.cwra_chunk_size = 3;
	repair.cwra_checksums.cwra_checksums_len = 3;
	repair.cwra_checksums.cwra_checksums_val = checksums;
	ck_assert_int_eq(reffs_v4_checksum_plan_repair_request(
				 &repair, CHECKSUM_ALG_CRC32C, planned, 3,
				 &count),
			 -EINVAL);
	ck_assert_mem_eq(saved, planned, sizeof(planned));
	ck_assert_uint_eq(count, 3);
}
END_TEST

START_TEST(test_v4_checksum_plan_multichunk_and_binding)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4];
	checksum4 checksums[3];
	CHUNK_WRITE4args args;
	chunk_guard4 guards[3] = {
		{ .cg_gen_id = 1, .cg_client_id = 23 },
		{ .cg_gen_id = 2, .cg_client_id = 23 },
		{ .cg_gen_id = 3, .cg_client_id = 23 },
	};
	struct reffs_v4_checksum_entry out[3];
	uint8_t expected[64];
	uint32_t expected_len = 0;
	size_t count = 0, successes = 0;

	plan_fixture(&args, checksums, values, ids, payload);
	ck_assert_int_eq(reffs_v4_checksum_plan_write(&args, guards, 3,
						      CHECKSUM_ALG_CRC32, out,
						      3, &count, &successes),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_uint_eq(successes, 3);
	for (uint32_t i = 0; i < 3; i++) {
		ck_assert_int_eq(out[i].status, NFS4_OK);
		ck_assert_uint_eq(out[i].owner.co_id, ids[i]);
		ck_assert_uint_eq(out[i].assigned_guard.cg_gen_id, i + 1);
		ck_assert_uint_eq(out[i].effective_len, i == 2 ? 1 : 3);
		ck_assert_uint_eq(out[i].stored_checksum_len, 4);
		ck_assert_int_eq(
			chunk_checksum_generation_digest(
				CHECKSUM_ALG_CRC32, &guards[i], &out[i].owner,
				31, (const uint8_t *)payload + i * 3,
				out[i].effective_len, expected, &expected_len),
			0);
		ck_assert_int_eq(memcmp(out[i].stored_checksum, expected, 4),
				 0);
	}
	/* A request digest is not the stored-generation digest. */
	ck_assert_int_ne(memcmp(out[0].stored_checksum, values[0], 4), 0);
	values[1][0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(&args, guards, 3,
						      CHECKSUM_ALG_CRC32, out,
						      3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 2);
	ck_assert_int_eq(out[0].status, NFS4_OK);
	ck_assert_int_eq(out[1].status, NFS4ERR_IO);
	ck_assert_uint_eq(out[1].assigned_guard.cg_gen_id, 0);
	ck_assert_uint_eq(out[1].assigned_guard.cg_client_id, 0);
	ck_assert_uint_eq(out[1].stored_checksum_len, 0);
	ck_assert_int_eq(out[2].status, NFS4_OK);
	values[1][0] ^= 1;
	args.cwa_payload_id++;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(&args, guards, 3,
						      CHECKSUM_ALG_CRC32, out,
						      3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 0);
	for (uint32_t i = 0; i < 3; i++)
		ck_assert_int_eq(out[i].status, NFS4ERR_IO);
}
END_TEST

START_TEST(test_v4_checksum_plan_absent_checksums_and_repair)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4];
	checksum4 checksums[3];
	CHUNK_WRITE4args args;
	CHUNK_WRITE_REPAIR4args repair;
	chunk_guard4 guards[3] = {
		{ .cg_gen_id = 1, .cg_client_id = 23 },
		{ .cg_gen_id = 2, .cg_client_id = 23 },
		{ .cg_gen_id = 3, .cg_client_id = 23 },
	};
	struct reffs_v4_checksum_entry out[3];
	size_t count = 0, successes = 0;

	plan_fixture(&args, checksums, values, ids, payload);
	args.cwa_checksums.cwa_checksums_len = 0;
	args.cwa_checksums.cwa_checksums_val = NULL;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(&args, guards, 3,
						      CHECKSUM_ALG_CRC32, out,
						      3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 3);
	for (uint32_t i = 0; i < 3; i++)
		ck_assert_uint_eq(out[i].stored_checksum_len, 4);
	repair = (CHUNK_WRITE_REPAIR4args){
		.cwra_cohort_id = 17,
		.cwra_client_id = 23,
		.cwra_co_ids = { .cwra_co_ids_len = 3, .cwra_co_ids_val = ids },
		.cwra_payload_id = 31,
		.cwra_chunk_size = 3,
		.cwra_checksums = { .cwra_checksums_len = 3,
				    .cwra_checksums_val = checksums },
		.cwra_chunks = { .cwra_chunks_len = 7,
				 .cwra_chunks_val = payload },
	};
	ck_assert_int_eq(reffs_v4_checksum_plan_repair(&repair, guards, 3,
						       CHECKSUM_ALG_CRC32, out,
						       3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 3);
	values[2][0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_repair(&repair, guards, 3,
						       CHECKSUM_ALG_CRC32, out,
						       3, &count, &successes),
			 0);
	ck_assert_uint_eq(successes, 2);
	ck_assert_int_eq(out[2].status, NFS4ERR_IO);
}
END_TEST

START_TEST(test_v4_checksum_plan_refusal_keeps_outputs)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4];
	checksum4 checksums[3];
	CHUNK_WRITE4args args;
	chunk_guard4 guards[3] = {
		{ .cg_client_id = 23 },
		{ .cg_client_id = 23 },
		{ .cg_client_id = 23 },
	};
	struct reffs_v4_checksum_entry out[3], original[3];
	size_t count = 55, successes = 66;

	plan_fixture(&args, checksums, values, ids, payload);
	memset(out, 0xa5, sizeof(out));
	memcpy(original, out, sizeof(out));
#define CHECK_REFUSAL()                                                        \
	do {                                                                   \
		ck_assert_int_eq(reffs_v4_checksum_plan_write(                 \
					 &args, guards, 3, CHECKSUM_ALG_CRC32, \
					 out, 3, &count, &successes),          \
				 -EINVAL);                                     \
		ck_assert_int_eq(memcmp(out, original, sizeof(out)), 0);       \
		ck_assert_uint_eq(count, 55);                                  \
		ck_assert_uint_eq(successes, 66);                              \
	} while (0)
	args.cwa_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	CHECK_REFUSAL();
	args.cwa_chunk_size = 3;
	ids[1] = ids[0];
	CHECK_REFUSAL();
	ids[1] = 42;
	checksums[1].cs_value.cs_value_len = 3;
	CHECK_REFUSAL();
	checksums[1].cs_value.cs_value_len = 4;
	guards[2].cg_client_id = 99;
	CHECK_REFUSAL();
	guards[2].cg_client_id = 23;
	args.cwa_checksums.cwa_checksums_len = 2;
	CHECK_REFUSAL();
	args.cwa_checksums.cwa_checksums_len = 3;
	args.cwa_client_id = 0;
	guards[0].cg_client_id = 0;
	guards[1].cg_client_id = 0;
	guards[2].cg_client_id = 0;
	CHECK_REFUSAL();
	args.cwa_client_id = UINT32_MAX;
	guards[0].cg_client_id = UINT32_MAX;
	guards[1].cg_client_id = UINT32_MAX;
	guards[2].cg_client_id = UINT32_MAX;
	CHECK_REFUSAL();
	args.cwa_client_id = 23;
	guards[0].cg_client_id = 23;
	guards[1].cg_client_id = 23;
	guards[2].cg_client_id = 23;
	args.cwa_offset = UINT64_MAX;
	CHECK_REFUSAL();
	args.cwa_offset = 0;
	args.cwa_flags = 2;
	CHECK_REFUSAL();
	args.cwa_flags = 0;
	args.cwa_stable = (stable_how4)3;
	CHECK_REFUSAL();
	args.cwa_stable = (stable_how4)-1;
	CHECK_REFUSAL();
	args.cwa_stable = UNSTABLE4;
	args.cwa_guard.cwg_check = 2;
	CHECK_REFUSAL();
#undef CHECK_REFUSAL
}
END_TEST

START_TEST(test_v4_checksum_plan_empty_payload)
{
	CHUNK_WRITE4args write = {
		.cwa_client_id = 23,
		.cwa_chunk_size = 3,
	};
	CHUNK_WRITE_REPAIR4args repair = {
		.cwra_client_id = 23,
		.cwra_chunk_size = 3,
	};
	size_t count = 77, successes = 88;

	ck_assert_int_eq(reffs_v4_checksum_plan_write(&write, NULL, 0,
						      CHECKSUM_ALG_CRC32, NULL,
						      0, &count, &successes),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(successes, 0);
	count = 77;
	successes = 88;
	ck_assert_int_eq(reffs_v4_checksum_plan_repair(&repair, NULL, 0,
						       CHECKSUM_ALG_CRC32, NULL,
						       0, &count, &successes),
			 0);
	ck_assert_uint_eq(count, 0);
	ck_assert_uint_eq(successes, 0);
	write.cwa_chunk_size = CHUNK_MAX_PAYLOAD_BYTES + 1;
	count = 77;
	successes = 88;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(&write, NULL, 0,
						      CHECKSUM_ALG_CRC32, NULL,
						      0, &count, &successes),
			 -EINVAL);
	ck_assert_uint_eq(count, 77);
	ck_assert_uint_eq(successes, 88);
}
END_TEST

START_TEST(test_v4_read_plan_verifies_stored_then_covers_current_guard)
{
	uint8_t payload[3] = { 0xaa, 0xbb, 0xcc };
	struct reffs_v4_retained_generation joined = {
		.guard_gen = 7,
		.guard_client = 8,
		.owner_cohort = 9,
		.owner_client = 10,
		.owner_id = 11,
		.payload_id = 12,
		.algorithm = CHECKSUM_ALG_CRC32,
		.payload = payload,
		.payload_len = sizeof(payload),
	};
	chunk_guard4 stored = { .cg_gen_id = 7, .cg_client_id = 8 };
	chunk_guard4 current = { .cg_gen_id = 17, .cg_client_id = 18 };
	chunk_owner4 owner = { .co_cohort_id = 9,
			       .co_client_id = 10,
			       .co_id = 11 };
	struct reffs_v4_read_entry_plan result, sentinel;
	uint8_t expected[64];
	uint32_t expected_len = 0;

	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &stored, &owner, 12,
				 payload, sizeof(payload), joined.checksum,
				 &joined.checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_generation(
				 &joined, &current, CHECKSUM_ALG_CRC32,
				 &result),
			 0);
	ck_assert_int_eq(result.status, NFS4_OK);
	ck_assert_ptr_eq(result.payload, payload);
	ck_assert_uint_eq(result.effective_len, sizeof(payload));
	ck_assert_uint_eq(result.current_guard.cg_gen_id, 17);
	ck_assert_uint_eq(result.response_checksum_len, 4);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &current, &owner, 12,
				 payload, sizeof(payload), expected,
				 &expected_len),
			 0);
	ck_assert_mem_eq(result.response_checksum, expected, 4);
	ck_assert_int_ne(memcmp(result.response_checksum, joined.checksum, 4),
			 0);
	sentinel = result;
	payload[0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_generation(
				 &joined, &current, CHECKSUM_ALG_CRC32,
				 &result),
			 -EBADMSG);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	payload[0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_generation(
				 &joined, &current, CHECKSUM_ALG_SHA256,
				 &result),
			 -EINVAL);
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
}
END_TEST

START_TEST(test_v4_read_plan_hole_is_exact_and_bounded)
{
	uint8_t payload[5], before[5];
	struct reffs_v4_read_entry_plan result, sentinel;
	chunk_guard4 zero_guard = { 0 };
	chunk_owner4 zero_owner = { 0 };
	uint8_t expected[64], zeros[5] = { 0 };
	uint32_t expected_len = 0;

	memset(payload, 0xa5, sizeof(payload));
	memset(&result, 0xa5, sizeof(result));
	memcpy(before, payload, sizeof(payload));
	sentinel = result;
	ck_assert_int_eq(
		reffs_v4_checksum_plan_read_hole(CHUNK_MAX_PAYLOAD_BYTES + 1,
						 CHECKSUM_ALG_CRC32, payload,
						 sizeof(payload), &result),
		-EMSGSIZE);
	ck_assert_mem_eq(payload, before, sizeof(payload));
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(reffs_v4_checksum_plan_read_hole(5, CHECKSUM_ALG_CRC32,
							  payload, 4, &result),
			 -ENOSPC);
	ck_assert_mem_eq(payload, before, sizeof(payload));
	ck_assert_mem_eq(&result, &sentinel, sizeof(result));
	ck_assert_int_eq(
		reffs_v4_checksum_plan_read_hole(5, CHECKSUM_ALG_CRC32, payload,
						 sizeof(payload), &result),
		0);
	ck_assert_int_eq(result.status, NFS4ERR_NOENT);
	ck_assert_uint_eq(result.effective_len, 5);
	ck_assert_ptr_eq(result.payload, payload);
	ck_assert_mem_eq(payload, zeros, sizeof(payload));
	ck_assert_uint_eq(result.owner.co_client_id, 0);
	ck_assert_uint_eq(result.current_guard.cg_client_id, 0);
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &zero_guard, &zero_owner,
				 0, zeros, sizeof(zeros), expected,
				 &expected_len),
			 0);
	ck_assert_mem_eq(result.response_checksum, expected, 4);
}
END_TEST

START_TEST(test_v4_read_prefix_budgets_and_continuation)
{
	uint8_t payload[3] = { 1, 2, 3 };
	uint8_t digest[4] = { 0 };
	read_chunk4 wire = {
		.cr_checksum = { .cs_algorithm = CHECKSUM_ALG_CRC32,
				 .cs_value = { .cs_value_len = sizeof(digest),
					       .cs_value_val =
						       (char *)digest } },
		.cr_effective_len = sizeof(payload),
		.cr_status = NFS4_OK,
		.cr_chunk = { .cr_chunk_len = sizeof(payload),
			      .cr_chunk_val = (char *)payload },
	};
	struct reffs_v4_read_entry_plan entries[2] = {
		{ .status = NFS4_OK,
		  .payload = payload,
		  .effective_len = sizeof(payload),
		  .response_checksum_len = sizeof(digest) },
		{ .status = NFS4ERR_NOENT,
		  .payload = payload,
		  .effective_len = sizeof(payload),
		  .response_checksum_len = sizeof(digest) },
	};
	struct reffs_v4_read_prefix_plan result, before;
	u_long entry_bytes = xdr_sizeof((xdrproc_t)xdr_read_chunk4, &wire);

	/* The independent XDR encoder confirms the planner's entry width,
	 * including both opaque length words and payload padding. */
	ck_assert_uint_eq(entry_bytes, 60);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 entries, 2, 10, 2, 12, CHECKSUM_ALG_CRC32, 100,
				 100 + 2 * entry_bytes, &result),
			 0);
	ck_assert_int_eq(result.status, NFS4_OK);
	ck_assert_uint_eq(result.count, 2);
	ck_assert(result.eof);
	ck_assert_uint_eq(result.payload_bytes, 6);
	ck_assert_uint_eq(result.encoded_bytes, 100 + 2 * entry_bytes);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 entries, 2, 10, 2, 12, CHECKSUM_ALG_CRC32, 100,
				 100 + 2 * entry_bytes - 1, &result),
			 0);
	ck_assert_int_eq(result.status, NFS4_OK);
	ck_assert_uint_eq(result.count, 1);
	ck_assert(!result.eof);
	ck_assert_uint_eq(result.encoded_bytes, 100 + entry_bytes);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 entries, 2, 10, 2, 12, CHECKSUM_ALG_CRC32, 100,
				 100 + entry_bytes - 1, &result),
			 0);
	ck_assert_int_eq(result.status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(result.count, 0);
	ck_assert_uint_eq(result.encoded_bytes, 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(NULL, 0, 10, 2, 12,
							    CHECKSUM_ALG_CRC32,
							    100, 100, &result),
			 0);
	ck_assert_int_eq(result.status, NFS4_OK);
	ck_assert_uint_eq(result.count, 0);
	ck_assert(!result.eof);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(NULL, 0, 12, 2, 12,
							    CHECKSUM_ALG_CRC32,
							    100, 100, &result),
			 0);
	ck_assert(result.eof);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(NULL, 0, 10, 0, 12,
							    CHECKSUM_ALG_CRC32,
							    100, 100, &result),
			 0);
	ck_assert(!result.eof);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(NULL, 0, 10, 2, 12,
							    CHECKSUM_ALG_CRC32,
							    100, 99, &result),
			 0);
	ck_assert_int_eq(result.status, NFS4ERR_REP_TOO_BIG);
	result = (struct reffs_v4_read_prefix_plan){
		.status = NFS4ERR_IO,
		.count = 99,
		.encoded_bytes = 99,
	};
	before = result;
	entries[0].status = NFS4ERR_IO;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 entries, 2, 10, 2, 12, CHECKSUM_ALG_CRC32, 100,
				 UINT64_MAX, &result),
			 -EINVAL);
	ck_assert_mem_eq(&result, &before, sizeof(result));
	entries[0].status = NFS4_OK;
	entries[0].response_checksum_len = 0;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 entries, 2, 10, 2, 12, CHECKSUM_ALG_CRC32, 100,
				 UINT64_MAX, &result),
			 -EINVAL);
	ck_assert_mem_eq(&result, &before, sizeof(result));
}
END_TEST

START_TEST(test_v4_read_prefix_fixed_payload_ceiling)
{
	uint8_t *large = calloc(CHUNK_MAX_PAYLOAD_BYTES, 1);
	uint8_t second = 1;
	struct reffs_v4_read_entry_plan entries[2] = {
		{ .status = NFS4_OK,
		  .response_checksum_len = 4,
		  .effective_len = CHUNK_MAX_PAYLOAD_BYTES },
		{ .status = NFS4_OK,
		  .response_checksum_len = 4,
		  .payload = &second,
		  .effective_len = 1 },
	};
	struct reffs_v4_read_prefix_plan result;

	ck_assert_ptr_nonnull(large);
	entries[0].payload = large;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 entries, 2, 0, 2, 2, CHECKSUM_ALG_CRC32, 100,
				 UINT64_MAX, &result),
			 0);
	ck_assert_int_eq(result.status, NFS4_OK);
	ck_assert_uint_eq(result.count, 1);
	ck_assert(!result.eof);
	ck_assert_uint_eq(result.payload_bytes, CHUNK_MAX_PAYLOAD_BYTES);
	ck_assert_uint_eq(result.encoded_bytes,
			  100 + 52 + 4 + CHUNK_MAX_PAYLOAD_BYTES);
	free(large);
}
END_TEST

START_TEST(test_v4_read_wire_materialization_and_void_error)
{
	uint8_t visible[] = { 0x41, 0x42, 0x43 };
	uint8_t hole[] = { 0, 0, 0 };
	uint8_t encoded[256];
	struct reffs_v4_read_entry_plan entries[2] = {
		{ .status = NFS4_OK,
		  .payload = visible,
		  .effective_len = sizeof(visible),
		  .owner = { .co_cohort_id = 7, .co_client_id = 8, .co_id = 9 },
		  .current_guard = { .cg_gen_id = 11, .cg_client_id = 8 },
		  .payload_id = 12 },
		{ .status = NFS4ERR_NOENT,
		  .payload = hole,
		  .effective_len = sizeof(hole) },
	};
	struct reffs_v4_read_prefix_plan prefix;
	CHUNK_READ4res wire, decoded = { 0 }, unchanged;
	XDR xdr;
	unsigned int length;

	for (unsigned int i = 0; i < 2; i++)
		ck_assert_int_eq(
			chunk_checksum_generation_digest(
				CHECKSUM_ALG_CRC32, &entries[i].current_guard,
				&entries[i].owner, entries[i].payload_id,
				entries[i].payload, entries[i].effective_len,
				entries[i].response_checksum,
				&entries[i].response_checksum_len),
			0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(entries, 2, 0, 2, 2,
							    CHECKSUM_ALG_CRC32,
							    100, 220, &prefix),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, entries,
							  CHECKSUM_ALG_CRC32,
							  100, &wire),
			 0);
	ck_assert_int_eq(wire.crr_status, NFS4_OK);
	ck_assert_uint_eq(
		wire.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 2);
	ck_assert(wire.CHUNK_READ4res_u.crr_resok4.crr_eof);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_READ4res, &wire),
			  132);
	visible[0] ^= 1;
	ck_assert_uint_eq(
		(unsigned char)wire.CHUNK_READ4res_u.crr_resok4.crr_chunks
			.crr_chunks_val[0]
			.cr_chunk.cr_chunk_val[0],
		0x41);
	xdrmem_create(&xdr, (char *)encoded, sizeof(encoded), XDR_ENCODE);
	ck_assert(xdr_CHUNK_READ4res(&xdr, &wire));
	length = xdr_getpos(&xdr);
	xdr_destroy(&xdr);
	ck_assert_uint_eq(length, 132);
	xdrmem_create(&xdr, (char *)encoded, length, XDR_DECODE);
	ck_assert(xdr_CHUNK_READ4res(&xdr, &decoded));
	xdr_destroy(&xdr);
	ck_assert_int_eq(decoded.crr_status, NFS4_OK);
	ck_assert_uint_eq(
		decoded.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len,
		2);
	ck_assert_int_eq(decoded.CHUNK_READ4res_u.crr_resok4.crr_chunks
				 .crr_chunks_val[1]
				 .cr_status,
			 NFS4ERR_NOENT);
	ck_assert_mem_eq(decoded.CHUNK_READ4res_u.crr_resok4.crr_chunks
				 .crr_chunks_val[1]
				 .cr_chunk.cr_chunk_val,
			 hole, sizeof(hole));
	xdr_free((xdrproc_t)xdr_CHUNK_READ4res, (char *)&decoded);
	reffs_v4_checksum_plan_read_wire_free(&wire);
	ck_assert_uint_eq(wire.crr_status, 0);
	visible[0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(entries, 2, 0, 2, 2,
							    CHECKSUM_ALG_CRC32,
							    100, 160, &prefix),
			 0);
	ck_assert_uint_eq(prefix.count, 1);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, entries,
							  CHECKSUM_ALG_CRC32,
							  100, &wire),
			 0);
	ck_assert_uint_eq(
		wire.CHUNK_READ4res_u.crr_resok4.crr_chunks.crr_chunks_len, 1);
	ck_assert(!wire.CHUNK_READ4res_u.crr_resok4.crr_eof);
	reffs_v4_checksum_plan_read_wire_free(&wire);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(entries, 2, 0, 2, 2,
							    CHECKSUM_ALG_CRC32,
							    100, 159, &prefix),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, entries,
							  CHECKSUM_ALG_CRC32,
							  100, &wire),
			 0);
	ck_assert_int_eq(wire.crr_status, NFS4ERR_REP_TOO_BIG);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_READ4res, &wire), 4);
	xdrmem_create(&xdr, (char *)encoded, sizeof(encoded), XDR_ENCODE);
	ck_assert(xdr_CHUNK_READ4res(&xdr, &wire));
	ck_assert_uint_eq(xdr_getpos(&xdr), 4);
	xdr_destroy(&xdr);
	reffs_v4_checksum_plan_read_wire_free(&wire);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(entries, 0, 2, 1, 2,
							    CHECKSUM_ALG_CRC32,
							    100, 100, &prefix),
			 0);
	ck_assert(prefix.eof);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(
				 &prefix, NULL, CHECKSUM_ALG_CRC32, 100, &wire),
			 0);
	ck_assert(wire.CHUNK_READ4res_u.crr_resok4.crr_eof);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_READ4res, &wire), 12);
	reffs_v4_checksum_plan_read_wire_free(&wire);

	memset(&wire, 0xa5, sizeof(wire));
	unchanged = wire;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(
				 &prefix, NULL, CHECKSUM_ALG_CRC32, 99, &wire),
			 -EBADMSG);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(entries, 1, 0, 2, 2,
							    CHECKSUM_ALG_CRC32,
							    100, 160, &prefix),
			 0);
	entries[0].response_checksum[0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, entries,
							  CHECKSUM_ALG_CRC32,
							  100, &wire),
			 -EBADMSG);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	entries[0].response_checksum[0] ^= 1;
	prefix.encoded_bytes--;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, entries,
							  CHECKSUM_ALG_CRC32,
							  100, &wire),
			 -EBADMSG);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(entries, 2, 0, 2, 2,
							    CHECKSUM_ALG_CRC32,
							    100, 220, &prefix),
			 0);
	hole[0] = 1;
	ck_assert_int_eq(chunk_checksum_generation_digest(
				 CHECKSUM_ALG_CRC32, &entries[1].current_guard,
				 &entries[1].owner, entries[1].payload_id, hole,
				 sizeof(hole), entries[1].response_checksum,
				 &entries[1].response_checksum_len),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, entries,
							  CHECKSUM_ALG_CRC32,
							  100, &wire),
			 -EINVAL);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	hole[0] = 0;
	ck_assert_int_eq(reffs_v4_checksum_plan_read_prefix(
				 NULL, 0, 2, 1, 2, CHECKSUM_ALG_CRC32,
				 UINT64_MAX, UINT64_MAX, &prefix),
			 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_wire(&prefix, NULL,
							  CHECKSUM_ALG_CRC32,
							  UINT64_MAX, &wire),
			 0);
	ck_assert(wire.CHUNK_READ4res_u.crr_resok4.crr_eof);
	reffs_v4_checksum_plan_read_wire_free(&wire);
}
END_TEST

START_TEST(test_v4_write_retained_read_flow)
{
	uint32_t ids[3] = { 41, 42, 43 };
	char payload[7] = { 1, 2, 3, 4, 5, 6, 7 };
	uint8_t values[3][4], encoded[256];
	checksum4 checksums[3];
	CHUNK_WRITE4args args;
	chunk_guard4 guards[3] = {
		{ .cg_gen_id = 1, .cg_client_id = 23 },
		{ .cg_gen_id = 2, .cg_client_id = 23 },
		{ .cg_gen_id = 3, .cg_client_id = 23 },
	};
	chunk_guard4 current = { .cg_gen_id = 9, .cg_client_id = 23 };
	struct reffs_v4_checksum_entry planned[3];
	struct reffs_v4_retained_generation record = { 0 }, decoded = { 0 };
	struct reffs_v4_read_entry_plan response = { 0 };
	size_t count = 0, successes = 0, encoded_len = 0;

	plan_fixture(&args, checksums, values, ids, payload);
	values[1][0] ^= 1;
	ck_assert_int_eq(reffs_v4_checksum_plan_write(
				 &args, guards, 3, CHECKSUM_ALG_CRC32, planned,
				 3, &count, &successes),
			 0);
	ck_assert_uint_eq(count, 3);
	ck_assert_uint_eq(successes, 2);
	ck_assert_int_eq(planned[0].status, NFS4_OK);
	ck_assert_int_eq(planned[1].status, NFS4ERR_IO);
	ck_assert_uint_eq(planned[1].assigned_guard.cg_gen_id, 0);
	ck_assert_uint_eq(planned[1].stored_checksum_len, 0);
	ck_assert_int_eq(planned[2].status, NFS4_OK);
	for (unsigned int i = 0; i < 16; i++) {
		record.store_id[i] = i + 1;
		record.super_id[i] = i + 17;
		record.file_id[i] = i + 33;
		record.generation_id[i] = i + 49;
	}
	record.inode_no = 17;
	record.index = 0;
	record.guard_gen = planned[0].assigned_guard.cg_gen_id;
	record.guard_client = planned[0].assigned_guard.cg_client_id;
	record.owner_cohort = planned[0].owner.co_cohort_id;
	record.owner_client = planned[0].owner.co_client_id;
	record.owner_id = planned[0].owner.co_id;
	record.payload_id = args.cwa_payload_id;
	record.algorithm = CHECKSUM_ALG_CRC32;
	record.checksum_len = planned[0].stored_checksum_len;
	memcpy(record.checksum, planned[0].stored_checksum,
	       record.checksum_len);
	record.payload = (const uint8_t *)payload;
	record.payload_len = planned[0].effective_len;
	ck_assert_int_eq(reffs_v4_retained_generation_encode(&record, encoded,
							     sizeof(encoded),
							     &encoded_len),
			 0);
	ck_assert_int_eq(reffs_v4_retained_generation_decode(
				 encoded, encoded_len, &decoded),
			 0);
	ck_assert_uint_eq(decoded.index, 0);
	ck_assert_uint_eq(decoded.owner_id, ids[0]);
	ck_assert_mem_eq(decoded.payload, payload, 3);
	ck_assert_int_eq(reffs_v4_checksum_plan_read_generation(
				 &decoded, &current, CHECKSUM_ALG_CRC32,
				 &response),
			 0);
	ck_assert_int_eq(response.status, NFS4_OK);
	ck_assert_uint_eq(response.current_guard.cg_gen_id, 9);
	ck_assert_mem_eq(response.payload, payload, 3);
	ck_assert_int_ne(memcmp(response.response_checksum, decoded.checksum,
				decoded.checksum_len),
			 0);
}
END_TEST

START_TEST(test_v4_write_wire_materializes_all_outcomes)
{
	struct reffs_v4_write_result_entry entries[3] = {
		{ .status = NFS4_OK, .owner = { 17, 23, 41 } },
		{ .status = NFS4ERR_IO, .owner = { 17, 23, 42 } },
		{ .status = NFS4_OK,
		  .activated = true,
		  .owner = { 17, 23, 43 } },
	};
	const uint8_t verifier[NFS4_VERIFIER_SIZE] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	CHUNK_WRITE4res wire = { 0 }, decoded = { 0 }, unchanged;
	CHUNK_WRITE4res too_big = { .cwr_status = NFS4ERR_REP_TOO_BIG };
	uint8_t encoded[128];
	CHUNK_WRITE4resok *ok;
	XDR xdr;
	u_int length;

	memset(&wire, 0xa5, sizeof(wire));
	unchanged = wire;
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, UNSTABLE4, FILE_SYNC4, verifier,
				 104, &wire),
			 -EINVAL);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	memset(&wire, 0, sizeof(wire));
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, DATA_SYNC4, FILE_SYNC4, verifier,
				 104, &wire),
			 0);
	ck_assert_int_eq(wire.cwr_status, NFS4_OK);
	ok = &wire.CHUNK_WRITE4res_u.cwr_resok4;
	ck_assert_uint_eq(ok->cwr_count, 2);
	ck_assert_int_eq(ok->cwr_committed, FILE_SYNC4);
	ck_assert_mem_eq(ok->cwr_writeverf, verifier, sizeof(verifier));
	ck_assert_uint_eq(ok->cwr_block_status.cwr_block_status_len, 3);
	ck_assert_uint_eq(ok->cwr_block_activated.cwr_block_activated_len, 3);
	ck_assert_uint_eq(ok->cwr_owners.cwr_owners_len, 3);
	ck_assert_int_eq(ok->cwr_block_status.cwr_block_status_val[1],
			 NFS4ERR_IO);
	ck_assert(!ok->cwr_block_activated.cwr_block_activated_val[1]);
	ck_assert(ok->cwr_block_activated.cwr_block_activated_val[2]);
	ck_assert_uint_eq(ok->cwr_owners.cwr_owners_val[1].co_id, 42);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_WRITE4res, &wire),
			  104);
	xdrmem_create(&xdr, (char *)encoded, sizeof(encoded), XDR_ENCODE);
	ck_assert(xdr_CHUNK_WRITE4res(&xdr, &wire));
	length = xdr_getpos(&xdr);
	xdr_destroy(&xdr);
	ck_assert_uint_eq(length, 104);
	xdrmem_create(&xdr, (char *)encoded, length, XDR_DECODE);
	ck_assert(xdr_CHUNK_WRITE4res(&xdr, &decoded));
	xdr_destroy(&xdr);
	ck_assert_uint_eq(decoded.CHUNK_WRITE4res_u.cwr_resok4.cwr_count, 2);
	ck_assert_uint_eq(decoded.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners
				  .cwr_owners_val[2]
				  .co_id,
			  43);
	xdr_free((xdrproc_t)xdr_CHUNK_WRITE4res, (char *)&decoded);
	reffs_v4_checksum_plan_write_wire_free(&wire);
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, FILE_SYNC4, FILE_SYNC4, verifier,
				 104, &wire),
			 0);
	ck_assert(wire.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_activated
			  .cwr_block_activated_val[2]);
	reffs_v4_checksum_plan_write_wire_free(&wire);
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(NULL, 0, FILE_SYNC4,
							   FILE_SYNC4, verifier,
							   32, &wire),
			 0);
	ck_assert_uint_eq(wire.CHUNK_WRITE4res_u.cwr_resok4.cwr_count, 0);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_WRITE4res, &wire),
			  32);
	reffs_v4_checksum_plan_write_wire_free(&wire);
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire_budget(3, 104), 0);
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire_budget(3, 103),
			 -EMSGSIZE);
	ck_assert_uint_eq(xdr_sizeof((xdrproc_t)xdr_CHUNK_WRITE4res, &too_big),
			  4);
	entries[0].status = NFS4ERR_IO;
	entries[2].status = NFS4ERR_IO;
	entries[2].activated = false;
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, UNSTABLE4, FILE_SYNC4, verifier,
				 104, &wire),
			 0);
	ck_assert_uint_eq(wire.CHUNK_WRITE4res_u.cwr_resok4.cwr_count, 0);
	ck_assert_uint_eq(wire.CHUNK_WRITE4res_u.cwr_resok4.cwr_block_status
				  .cwr_block_status_len,
			  3);
	ck_assert_uint_eq(wire.CHUNK_WRITE4res_u.cwr_resok4.cwr_owners
				  .cwr_owners_val[2]
				  .co_id,
			  43);
	reffs_v4_checksum_plan_write_wire_free(&wire);
	memset(&wire, 0xa5, sizeof(wire));
	unchanged = wire;
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, UNSTABLE4, FILE_SYNC4, verifier,
				 103, &wire),
			 -EMSGSIZE);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, UNSTABLE4, FILE_SYNC4, verifier, 3,
				 &wire),
			 -ENOSPC);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	entries[1].activated = true;
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, UNSTABLE4, FILE_SYNC4, verifier,
				 104, &wire),
			 -EINVAL);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	entries[1].activated = false;
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, FILE_SYNC4, UNSTABLE4, verifier,
				 104, &wire),
			 -EINVAL);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
	entries[0].owner.co_client_id = 0;
	ck_assert_int_eq(reffs_v4_checksum_plan_write_wire(
				 entries, 3, UNSTABLE4, FILE_SYNC4, verifier,
				 104, &wire),
			 -EINVAL);
	ck_assert_mem_eq(&wire, &unchanged, sizeof(wire));
}
END_TEST

static Suite *chunk_checksum_suite(void)
{
	Suite *suite = suite_create("chunk_checksum");
	TCase *test_case = tcase_create("core");

	tcase_add_test(test_case, test_registered_known_answers);
	tcase_add_test(test_case, test_fletcher4_wire_value);
	tcase_add_test(test_case, test_none_and_invalid_inputs);
	tcase_add_test(test_case, test_pack_and_verify);
	tcase_add_test(test_case, test_canonical_request_and_generation_bytes);
	tcase_add_test(test_case, test_canonical_input_refusal_keeps_output);
	tcase_add_test(test_case, test_canonical_digest_known_answers);
	tcase_add_test(test_case, test_canonical_verify_uses_covered_fields);
	tcase_add_test(test_case, test_canonical_decoded_entry_binding);
	tcase_add_test(test_case,
		       test_canonical_streaming_equivalence_and_refusal);
	tcase_add_test(test_case,
		       test_canonical_stored_and_noent_corpus_vectors);
	tcase_add_test(test_case, test_v4_request_checksum_plan_multichunk);
	tcase_add_test(test_case,
		       test_v4_request_checksum_plan_refusal_and_empty);
	tcase_add_test(test_case, test_v4_repair_request_checksum_plan);
	tcase_add_test(test_case, test_v4_checksum_plan_multichunk_and_binding);
	tcase_add_test(test_case,
		       test_v4_checksum_plan_absent_checksums_and_repair);
	tcase_add_test(test_case, test_v4_checksum_plan_refusal_keeps_outputs);
	tcase_add_test(test_case, test_v4_checksum_plan_empty_payload);
	tcase_add_test(test_case, test_v4_write_wire_materializes_all_outcomes);
	tcase_add_test(
		test_case,
		test_v4_read_plan_verifies_stored_then_covers_current_guard);
	tcase_add_test(test_case, test_v4_read_plan_hole_is_exact_and_bounded);
	tcase_add_test(test_case, test_v4_read_prefix_budgets_and_continuation);
	tcase_add_test(test_case, test_v4_read_prefix_fixed_payload_ceiling);
	tcase_add_test(test_case,
		       test_v4_read_wire_materialization_and_void_error);
	tcase_add_test(test_case, test_v4_write_retained_read_flow);
	suite_add_tcase(suite, test_case);
	return suite;
}

int main(void)
{
	Suite *suite = chunk_checksum_suite();
	SRunner *runner = srunner_create(suite);

	srunner_run_all(runner, CK_NORMAL);
	int failed = srunner_ntests_failed(runner);

	srunner_free(runner);
	return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
