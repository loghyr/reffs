/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <check.h>
#include <openssl/sha.h>

#include "reffs/v2_policy_codec.h"

static struct reffs_v2_policy_record sample(uint32_t count)
{
	struct reffs_v2_policy_record record = { 0 };

	record.sb_id = 17;
	record.super_id[0] = 0x12;
	record.super_id[15] = 0x34;
	record.generation_id[0] = 0x56;
	record.generation_id[15] = 0x78;
	record.count = count;
	for (uint32_t i = 0; i < count && i < SB_MAX_CLIENT_RULES; i++) {
		struct reffs_v2_policy_rule *rule = &record.rules[i];

		strcpy(rule->match, "*");
		rule->flags = SRCR_RW | SRCR_ROOT_SQUASH;
		rule->nflavors = 2;
		rule->flavors[0] = REFFS_AUTH_SYS;
		rule->flavors[1] = REFFS_AUTH_KRB5P;
	}
	return record;
}

static void reseal(uint8_t *bytes, size_t length)
{
	ck_assert_ptr_nonnull(
		SHA256(bytes, length - REFFS_V2_POLICY_SEAL_LEN,
		       bytes + length - REFFS_V2_POLICY_SEAL_LEN));
}

START_TEST(test_empty_and_maximum_policy)
{
	struct reffs_v2_policy_record input = sample(0), output = { 0 };
	/* Independently packed with Python struct/hashlib, not this codec. */
	static const uint8_t one_rule_seal[32] = {
		0xd3, 0xfd, 0xb6, 0x51, 0x88, 0xb3, 0x81, 0x47,
		0xd7, 0x94, 0xee, 0x47, 0x19, 0x7a, 0x40, 0xa6,
		0x3c, 0x5d, 0x25, 0x8c, 0x81, 0x75, 0x99, 0xa2,
		0x54, 0x0f, 0xe8, 0x94, 0x6e, 0xdc, 0x78, 0x29,
	};
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	size_t written = 0;

	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 0);
	ck_assert_uint_eq(written, REFFS_V2_POLICY_HEADER_LEN +
					   REFFS_V2_POLICY_SEAL_LEN);
	ck_assert_mem_eq(bytes, "RPL2", 4);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 0);
	ck_assert_uint_eq(output.count, 0);
	ck_assert_mem_eq(output.generation_id, input.generation_id, 16);
	input = sample(1);
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 0);
	ck_assert_uint_eq(written, REFFS_V2_POLICY_HEADER_LEN +
					   REFFS_V2_POLICY_RULE_LEN +
					   REFFS_V2_POLICY_SEAL_LEN);
	ck_assert_mem_eq(bytes + written - REFFS_V2_POLICY_SEAL_LEN,
			 one_rule_seal, sizeof(one_rule_seal));

	input = sample(SB_MAX_CLIENT_RULES);
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 0);
	ck_assert_uint_eq(written, REFFS_V2_POLICY_MAX_LEN);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 0);
	ck_assert_uint_eq(output.count, SB_MAX_CLIENT_RULES);
	ck_assert_str_eq(output.rules[31].match, "*");
	ck_assert_uint_eq(output.rules[31].nflavors, 2);
	ck_assert_uint_eq(output.rules[31].flavors[1], REFFS_AUTH_KRB5P);
}
END_TEST

START_TEST(test_encode_refusal_preserves_output)
{
	struct reffs_v2_policy_record input = sample(1);
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN];
	size_t written = 77;

	memset(bytes, 0xa5, sizeof(bytes));
	input.count = SB_MAX_CLIENT_RULES + 1;
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	input.rules[0].nflavors = SB_REGISTRY_MAX_FLAVORS + 1;
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	input.rules[0].flags = 1U << 31;
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	memset(input.rules[0].match, 'x', sizeof(input.rules[0].match));
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	input.rules[0].match[2] = 'x';
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	input.rules[0].flavors[2] = REFFS_AUTH_SYS;
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	memset(input.generation_id, 0, sizeof(input.generation_id));
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 -EINVAL);
	input = sample(1);
	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, 1, &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 77);
	for (size_t i = 0; i < sizeof(bytes); i++)
		ck_assert_uint_eq(bytes[i], 0xa5);
}
END_TEST

START_TEST(test_decode_refusal_preserves_output)
{
	struct reffs_v2_policy_record input = sample(1), output;
	uint8_t bytes[REFFS_V2_POLICY_MAX_LEN],
		original[REFFS_V2_POLICY_MAX_LEN];
	uint8_t wrong_super[16] = { 1 };
	uint8_t zero_super[16] = { 0 };
	size_t written;

	ck_assert_int_eq(reffs_v2_policy_encode(&input, bytes, sizeof(bytes),
						&written),
			 0);
	memcpy(original, bytes, written);
	memset(&output, 0xa5, sizeof(output));
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, 18,
						input.super_id, &output),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						wrong_super, &output),
			 -EBADMSG);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						zero_super, &output),
			 -EINVAL);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written - 1, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	bytes[56] ^= 1;
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	memcpy(bytes, original, written);
	bytes[7] = 3; /* unknown version with a valid seal */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	memcpy(bytes, original, written);
	memset(bytes + 40, 0, 16); /* missing generation identity */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	memcpy(bytes, original, written);
	bytes[195] = 2; /* unknown first flavor */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	memcpy(bytes, original, written);
	bytes[200] = 1; /* nonzero unused flavor */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);

	memcpy(bytes, original, written);
	bytes[184] = 1; /* unknown high flag, with a valid seal */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	memcpy(bytes, original, written);
	bytes[188] = 1; /* flavor count above the fixed field */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	memcpy(bytes, original, written);
	bytes[58] = 1; /* nonzero match padding */
	reseal(bytes, written);
	ck_assert_int_eq(reffs_v2_policy_decode(bytes, written, input.sb_id,
						input.super_id, &output),
			 -EBADMSG);
	for (size_t i = 0; i < sizeof(output); i++)
		ck_assert_uint_eq(((uint8_t *)&output)[i], 0xa5);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("v2_policy_codec");
	TCase *tc = tcase_create("pure bytes");
	SRunner *runner;
	int failures;

	tcase_add_test(tc, test_empty_and_maximum_policy);
	tcase_add_test(tc, test_encode_refusal_preserves_output);
	tcase_add_test(tc, test_decode_refusal_preserves_output);
	suite_add_tcase(suite, tc);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? 1 : 0;
}
