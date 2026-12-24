/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * Unit tests for the Linux md P+Q double-parity encoding wrapper
 * (lib/ec/linux_md.c).  Mirrors the case-coverage of rs_test.c
 * and snapraid_test.c.
 *
 * Also includes a wire-compat cross-check against
 * FFV2_ENCODING_SNAPRAID_CAUCHY at m=2.  SnapRAID's first two
 * Cauchy-matrix rows reproduce Linux md's P+Q coefficients
 * byte-for-byte.
 * test_wire_compat_with_snapraid_at_m2 verifies this at k=4
 * and k=6.
 */

#include <check.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "reffs/ec.h"

#define SHARD_LEN 4096

static void fill_pattern(uint8_t *buf, size_t len, int shard_idx)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = (uint8_t)((shard_idx * 37 + i * 7 + 13) & 0xff);
}

START_TEST(test_init_valid)
{
	struct ec_encoding *c = ec_linux_md_create(4);

	ck_assert_ptr_nonnull(c);
	ck_assert_int_eq(c->ec_k, 4);
	ck_assert_int_eq(c->ec_m, 2);
	ck_assert_str_eq(c->ec_name, "linux-md-raid6");
	ec_encoding_destroy(c);
}
END_TEST

START_TEST(test_init_invalid)
{
	ck_assert_ptr_null(ec_linux_md_create(0));
	ck_assert_ptr_null(ec_linux_md_create(1)); /* below LINUX_MD_MIN_DATA */
	ck_assert_ptr_null(ec_linux_md_create(254));
	ck_assert_ptr_null(ec_linux_md_create(-1));
}
END_TEST

/* draft-haynes-nfsv4-flexfiles-v2-linux-md-raid points to the RS
 * Interoperability Test Vectors k=3,m=2 table. Expected bytes are
 * copied from that table, independently of Reffs' RS encoder. */
START_TEST(test_draft_vector_k3m2)
{
	static const uint8_t vectors[][5] = {
		{ 0x00, 0x00, 0x00, 0x00, 0x00 },
		{ 0x01, 0x02, 0x03, 0x00, 0x09 },
		{ 0x80, 0x00, 0x00, 0x80, 0x80 },
		{ 0x00, 0x80, 0x00, 0x80, 0x1d },
		{ 0x00, 0x00, 0x80, 0x80, 0x3a },
		{ 0x37, 0x91, 0xac, 0x0a, 0x82 },
	};
	struct ec_encoding *c = ec_linux_md_create(3);

	ck_assert_ptr_nonnull(c);
	for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
		uint8_t in[3] = { vectors[i][0], vectors[i][1], vectors[i][2] };
		uint8_t out[2] = { 0, 0 };
		uint8_t *data[3] = { &in[0], &in[1], &in[2] };
		uint8_t *parity[2] = { &out[0], &out[1] };

		ck_assert_int_eq(c->ec_encode(c, data, parity, 1), 0);
		ck_assert_msg(out[0] == vectors[i][3] &&
			      out[1] == vectors[i][4],
			      "md k=3,m=2 vector %zu: got P=0x%02x Q=0x%02x, want P=0x%02x Q=0x%02x",
			      i, out[0], out[1], vectors[i][3], vectors[i][4]);
	}
	ec_encoding_destroy(c);
}
END_TEST

static void roundtrip_at_len(int k, int nmiss, const int *miss, size_t len)
{
	struct ec_encoding *c = ec_linux_md_create(k);

	ck_assert_ptr_nonnull(c);

	int n = k + 2;
	uint8_t **orig = calloc(n, sizeof(*orig));
	uint8_t **shards = calloc(n, sizeof(*shards));
	uint8_t **data = calloc(k, sizeof(*data));
	uint8_t *parity[2];
	bool *present = calloc(n, sizeof(*present));

	for (int i = 0; i < n; i++) {
		orig[i] = calloc(len, 1);
		shards[i] = calloc(len, 1);
		present[i] = true;
	}
	for (int i = 0; i < k; i++) {
		fill_pattern(orig[i], len, i);
		memcpy(shards[i], orig[i], len);
		data[i] = shards[i];
	}
	parity[0] = shards[k];
	parity[1] = shards[k + 1];

	ck_assert_int_eq(c->ec_encode(c, data, parity, len), 0);
	memcpy(orig[k], shards[k], len);
	memcpy(orig[k + 1], shards[k + 1], len);

	for (int j = 0; j < nmiss; j++) {
		memset(shards[miss[j]], 0, len);
		present[miss[j]] = false;
	}

	ck_assert_int_eq(c->ec_decode(c, shards, present, len), 0);

	for (int i = 0; i < n; i++)
		ck_assert_mem_eq(shards[i], orig[i], len);

	for (int i = 0; i < n; i++) {
		free(orig[i]);
		free(shards[i]);
	}
	free(orig);
	free(shards);
	free(data);
	free(present);
	ec_encoding_destroy(c);
}

static void roundtrip(int k, int nmiss, const int *miss)
{
	roundtrip_at_len(k, nmiss, miss, SHARD_LEN);
}

START_TEST(test_short_unaligned_roundtrips)
{
	static const size_t lengths[] = { 1, 7, 63, 64, 65, 4095, 4097 };
	static const int one_data[] = { 1 };
	static const int q_only[] = { 4 };
	static const int two_data[] = { 0, 2 };
	static const int data_p[] = { 0, 3 };
	static const int data_q[] = { 1, 4 };
	static const int p_q[] = { 3, 4 };

	for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		roundtrip_at_len(3, 1, one_data, lengths[i]);
		roundtrip_at_len(3, 1, q_only, lengths[i]);
		roundtrip_at_len(3, 2, two_data, lengths[i]);
		roundtrip_at_len(3, 2, data_p, lengths[i]);
		roundtrip_at_len(3, 2, data_q, lengths[i]);
		roundtrip_at_len(3, 2, p_q, lengths[i]);
	}
}
END_TEST

START_TEST(test_aligned_page_matches_rs)
{
	struct ec_encoding *md = ec_linux_md_create(3);
	struct ec_encoding *rs = ec_rs_create(3, 2);
	uint8_t *md_shards[5], *rs_shards[5];
	uint8_t *md_parity[2], *rs_parity[2];
	bool present[5] = { false, true, false, true, true };

	ck_assert_ptr_nonnull(md);
	ck_assert_ptr_nonnull(rs);
	for (int i = 0; i < 5; i++) {
		md_shards[i] = aligned_alloc(64, SHARD_LEN);
		rs_shards[i] = aligned_alloc(64, SHARD_LEN);
		ck_assert_ptr_nonnull(md_shards[i]);
		ck_assert_ptr_nonnull(rs_shards[i]);
		if (i < 3) {
			fill_pattern(md_shards[i], SHARD_LEN, i);
			memcpy(rs_shards[i], md_shards[i], SHARD_LEN);
		}
	}
	md_parity[0] = md_shards[3];
	md_parity[1] = md_shards[4];
	rs_parity[0] = rs_shards[3];
	rs_parity[1] = rs_shards[4];
	ck_assert_int_eq(md->ec_encode(md, md_shards, md_parity,
				      SHARD_LEN), 0);
	ck_assert_int_eq(rs->ec_encode(rs, rs_shards, rs_parity,
				      SHARD_LEN), 0);
	for (int i = 3; i < 5; i++)
		ck_assert_mem_eq(md_shards[i], rs_shards[i], SHARD_LEN);
	memset(md_shards[0], 0, SHARD_LEN);
	memset(md_shards[2], 0, SHARD_LEN);
	ck_assert_int_eq(md->ec_decode(md, md_shards, present,
				      SHARD_LEN), 0);
	for (int i = 0; i < 3; i++)
		ck_assert_mem_eq(md_shards[i], rs_shards[i], SHARD_LEN);
	for (int i = 0; i < 5; i++) {
		free(md_shards[i]);
		free(rs_shards[i]);
	}
	ec_encoding_destroy(md);
	ec_encoding_destroy(rs);
}
END_TEST

START_TEST(test_unaligned_page_matches_rs)
{
	struct ec_encoding *md = ec_linux_md_create(3);
	struct ec_encoding *rs = ec_rs_create(3, 2);
	uint8_t *raw[5], *md_shards[5], *rs_shards[5];
	uint8_t *md_parity[2], *rs_parity[2];
	bool present[5] = { true, false, true, true, false };

	ck_assert_ptr_nonnull(md);
	ck_assert_ptr_nonnull(rs);
	for (int i = 0; i < 5; i++) {
		raw[i] = malloc(SHARD_LEN + 1);
		ck_assert_ptr_nonnull(raw[i]);
		md_shards[i] = raw[i] + 1;
		rs_shards[i] = malloc(SHARD_LEN);
		ck_assert_ptr_nonnull(rs_shards[i]);
		if (i < 3) {
			fill_pattern(md_shards[i], SHARD_LEN, i);
			memcpy(rs_shards[i], md_shards[i], SHARD_LEN);
		}
	}
	md_parity[0] = md_shards[3];
	md_parity[1] = md_shards[4];
	rs_parity[0] = rs_shards[3];
	rs_parity[1] = rs_shards[4];
	ck_assert_int_eq(md->ec_encode(md, md_shards, md_parity,
				      SHARD_LEN), 0);
	ck_assert_int_eq(rs->ec_encode(rs, rs_shards, rs_parity,
				      SHARD_LEN), 0);
	for (int i = 3; i < 5; i++)
		ck_assert_mem_eq(md_shards[i], rs_shards[i], SHARD_LEN);
	memset(md_shards[1], 0, SHARD_LEN);
	memset(md_shards[4], 0, SHARD_LEN);
	ck_assert_int_eq(md->ec_decode(md, md_shards, present,
				      SHARD_LEN), 0);
	for (int i = 0; i < 3; i++)
		ck_assert_mem_eq(md_shards[i], rs_shards[i], SHARD_LEN);
	for (int i = 0; i < 5; i++) {
		free(raw[i]);
		free(rs_shards[i]);
	}
	ec_encoding_destroy(md);
	ec_encoding_destroy(rs);
}
END_TEST

START_TEST(test_roundtrip_no_loss)
{
	int miss[] = { 0 };

	roundtrip(4, 0, miss);
}
END_TEST

START_TEST(test_roundtrip_one_data)
{
	int miss[] = { 1 };

	roundtrip(4, 1, miss);
}
END_TEST

START_TEST(test_roundtrip_p_only)
{
	int miss[] = { 4 }; /* k=4, so P is at index 4 */

	roundtrip(4, 1, miss);
}
END_TEST

START_TEST(test_roundtrip_q_only)
{
	int miss[] = { 5 };

	roundtrip(4, 1, miss);
}
END_TEST

START_TEST(test_roundtrip_two_data)
{
	int miss[] = { 0, 3 };

	roundtrip(4, 2, miss);
}
END_TEST

START_TEST(test_roundtrip_data_plus_p)
{
	int miss[] = { 2, 4 };

	roundtrip(4, 2, miss);
}
END_TEST

START_TEST(test_roundtrip_data_plus_q)
{
	int miss[] = { 1, 5 };

	roundtrip(4, 2, miss);
}
END_TEST

START_TEST(test_roundtrip_p_plus_q)
{
	int miss[] = { 4, 5 };

	roundtrip(4, 2, miss);
}
END_TEST

START_TEST(test_decode_too_many_missing)
{
	int k = 4;
	int n = k + 2;
	struct ec_encoding *c = ec_linux_md_create(k);
	uint8_t *shards[6];
	bool present[6];

	ck_assert_ptr_nonnull(c);

	for (int i = 0; i < n; i++) {
		shards[i] = calloc(SHARD_LEN, 1);
		present[i] = true;
	}
	/* Drop 3 shards but only 2 parity blocks exist. */
	present[0] = false;
	present[1] = false;
	present[4] = false;

	ck_assert_int_eq(c->ec_decode(c, shards, present, SHARD_LEN), -EIO);

	for (int i = 0; i < n; i++)
		free(shards[i]);
	ec_encoding_destroy(c);
}
END_TEST

START_TEST(test_roundtrip_larger_k_two_data)
{
	/* Two data losses at k=8, m=2; both indices < p_idx=8. */
	int miss[] = { 3, 6 };

	roundtrip(8, 2, miss);
}
END_TEST

/*
 * k=1 previously tested here but ec_linux_md_create() now caps
 * at k >= 2 (LINUX_MD_MIN_DATA).  See linux_md.c: the vendored
 * raid6 SIMD dispatchers hand-unroll around n >= 4 disks and
 * misbehave at n = 3 (k=1 + P + Q).  Coverage of the k=1
 * boundary lives in test_init_invalid instead.
 */

START_TEST(test_zero_length_roundtrip)
{
	/* Encode + decode with shard_len == 0 must succeed and be a
	 * no-op.  Exercises the early-return in linux_md_encode /
	 * linux_md_decode without touching parity pointers. */
	struct ec_encoding *c = ec_linux_md_create(4);
	uint8_t *data[4] = { NULL, NULL, NULL, NULL };
	uint8_t *parity[2] = { NULL, NULL };
	uint8_t *shards[6] = { NULL };
	bool present[6] = { true, true, true, true, true, true };

	ck_assert_int_eq(c->ec_encode(c, data, parity, 0), 0);
	ck_assert_int_eq(c->ec_decode(c, shards, present, 0), 0);
	ec_encoding_destroy(c);
}
END_TEST

#ifdef REFFS_ENABLE_PRIVATE_ENCODINGS
/*
 * Wire-compat cross-check against SnapRAID at m=2.  Encode the
 * same data with both
 * encoders and memcmp the parity output.
 *
 * Only compiled when --enable-private-encodings brings the
 * SnapRAID encoder into the build; SnapRAID was removed from the
 * FFv2 standards-track registry on 2026-07-30 (StreamScale
 * exposure) and lives in the private range now, but the algebraic
 * cross-check remains valid whenever both encoders are present in
 * the same build.
 */
static void wire_compat_at_k(int k)
{
	int n = k + 2;
	struct ec_encoding *md = ec_linux_md_create(k);
	struct ec_encoding *sr = ec_snapraid_create(k, 2);

	ck_assert_ptr_nonnull(md);
	ck_assert_ptr_nonnull(sr);

	uint8_t **data_md = calloc(k, sizeof(*data_md));
	uint8_t **data_sr = calloc(k, sizeof(*data_sr));
	uint8_t *parity_md[2];
	uint8_t *parity_sr[2];

	for (int i = 0; i < k; i++) {
		data_md[i] = calloc(SHARD_LEN, 1);
		data_sr[i] = calloc(SHARD_LEN, 1);
		fill_pattern(data_md[i], SHARD_LEN, i);
		memcpy(data_sr[i], data_md[i], SHARD_LEN);
	}
	for (int i = 0; i < 2; i++) {
		parity_md[i] = calloc(SHARD_LEN, 1);
		parity_sr[i] = calloc(SHARD_LEN, 1);
	}

	ck_assert_int_eq(md->ec_encode(md, data_md, parity_md, SHARD_LEN), 0);
	ck_assert_int_eq(sr->ec_encode(sr, data_sr, parity_sr, SHARD_LEN), 0);

	/*
	 * P should agree between the two encoders: both are XOR of
	 * all data by construction.
	 */
	ck_assert_mem_eq(parity_md[0], parity_sr[0], SHARD_LEN);
	/*
	 * Q is the interesting cross-check -- Linux md computes Q as
	 * sum(2^i * data_i), SnapRAID's second Cauchy row per the
	 * IETF-126 on-list assertion should produce the same
	 * coefficients.
	 */
	ck_assert_mem_eq(parity_md[1], parity_sr[1], SHARD_LEN);

	for (int i = 0; i < k; i++) {
		free(data_md[i]);
		free(data_sr[i]);
	}
	free(data_md);
	free(data_sr);
	for (int i = 0; i < 2; i++) {
		free(parity_md[i]);
		free(parity_sr[i]);
	}
	ec_encoding_destroy(md);
	ec_encoding_destroy(sr);
	(void)n;
}

START_TEST(test_wire_compat_with_snapraid_k4)
{
	wire_compat_at_k(4);
}
END_TEST

START_TEST(test_wire_compat_with_snapraid_k6)
{
	wire_compat_at_k(6);
}
END_TEST
#endif /* REFFS_ENABLE_PRIVATE_ENCODINGS */

Suite *linux_md_suite(void)
{
	Suite *s = suite_create("linux_md");
	TCase *tc = tcase_create("basic");

	/*
	 * raid6_select_algo() runs a full per-arch dispatch benchmark
	 * (measures every SIMD variant against int64x{1,2,4,8}) once
	 * per fork, taking ~300-500 ms.  Check forks per test by
	 * default, so 15 tests run 15 dispatchers back-to-back.  The
	 * default 4-second Check timeout is too tight when the
	 * framework CPU-contends with the dispatcher.  Give each test
	 * 30 s -- ample headroom without hiding real bugs.
	 */
	tcase_set_timeout(tc, 30);

	tcase_add_test(tc, test_init_valid);
	tcase_add_test(tc, test_init_invalid);
	tcase_add_test(tc, test_draft_vector_k3m2);
	tcase_add_test(tc, test_short_unaligned_roundtrips);
	tcase_add_test(tc, test_aligned_page_matches_rs);
	tcase_add_test(tc, test_unaligned_page_matches_rs);
	tcase_add_test(tc, test_roundtrip_no_loss);
	tcase_add_test(tc, test_roundtrip_one_data);
	tcase_add_test(tc, test_roundtrip_p_only);
	tcase_add_test(tc, test_roundtrip_q_only);
	tcase_add_test(tc, test_roundtrip_two_data);
	tcase_add_test(tc, test_roundtrip_data_plus_p);
	tcase_add_test(tc, test_roundtrip_data_plus_q);
	tcase_add_test(tc, test_roundtrip_p_plus_q);
	tcase_add_test(tc, test_decode_too_many_missing);
	tcase_add_test(tc, test_roundtrip_larger_k_two_data);
	tcase_add_test(tc, test_zero_length_roundtrip);
#ifdef REFFS_ENABLE_PRIVATE_ENCODINGS
	tcase_add_test(tc, test_wire_compat_with_snapraid_k4);
	tcase_add_test(tc, test_wire_compat_with_snapraid_k6);
#endif
	suite_add_tcase(s, tc);
	return s;
}

int main(void)
{
	Suite *s = linux_md_suite();
	SRunner *sr = srunner_create(s);

	srunner_run_all(sr, CK_NORMAL);
	int failed = srunner_ntests_failed(sr);

	srunner_free(sr);
	return failed == 0 ? 0 : 1;
}
