/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
#define _GNU_SOURCE
#include <stdint.h>
#include <string.h>
#include <rpc/xdr.h>

#include "fs_test_harness.h"
#include "probe1_xdr.h"
#include "reffs/rpc.h"
#include "reffs/super_block.h"

extern struct rpc_operations_handler probe1_operations_handler[];
extern const size_t probe1_operations_handler_count;

static struct rpc_operations_handler *find_probe_op(uint32_t operation)
{
	for (size_t i = 0; i < probe1_operations_handler_count; i++)
		if (probe1_operations_handler[i].roh_operation == operation)
			return &probe1_operations_handler[i];
	return NULL;
}

START_TEST(test_probe1_native_scope)
{
	fs_test_setup();
	struct super_block *proxy = super_block_alloc(10, (char *)"/proxy",
						      REFFS_STORAGE_RAM, NULL);
	ck_assert(proxy);
	proxy->sb_listener_id = 1;
	struct super_block *native = super_block_alloc(10, (char *)"/native",
						       REFFS_STORAGE_RAM, NULL);
	ck_assert(native);
	SB_SET_STRIPE_UNIT1args set_args = {
		.ssu_id = 10,
		.ssu_stripe_unit = 4096,
	};
	probe_stat1 set_res = PROBE1_OK;
	struct protocol_handler ph = { .ph_args = &set_args,
				       .ph_res = &set_res };
	struct rpc_trans rt = { .rt_context = &ph };
	struct rpc_operations_handler *op =
		find_probe_op(PROBEPROC1_SB_SET_STRIPE_UNIT);
	ck_assert_ptr_nonnull(op);
	ck_assert_int_eq(op->roh_action(&rt), 0);
	ck_assert(set_res == PROBE1_OK);
	ck_assert(native->sb_stripe_unit == 4096);
	ck_assert(proxy->sb_stripe_unit == 0);

	SB_GET1args get_args = { .sga_id = 10 };
	SB_GET1res get_res = { 0 };
	ph.ph_args = &get_args;
	ph.ph_res = &get_res;
	op = find_probe_op(PROBEPROC1_SB_GET);
	ck_assert_ptr_nonnull(op);
	ck_assert_int_eq(op->roh_action(&rt), 0);
	ck_assert(get_res.sgr_status == PROBE1_OK);
	ck_assert(strcmp(get_res.SB_GET1res_u.sgr_resok.psi_path, "/native") ==
		  0);
	xdr_free((xdrproc_t)xdr_SB_GET1res, (char *)&get_res);

	SB_LIST1res list_res = { 0 };
	ph.ph_args = NULL;
	ph.ph_res = &list_res;
	op = find_probe_op(PROBEPROC1_SB_LIST);
	ck_assert_ptr_nonnull(op);
	ck_assert_int_eq(op->roh_action(&rt), 0);
	ck_assert(list_res.slr_status == PROBE1_OK);
	unsigned int overlap_count = 0;
	SB_LIST1resok *ok = &list_res.SB_LIST1res_u.slr_resok;
	for (unsigned int i = 0; i < ok->slr_sbs.slr_sbs_len; i++) {
		probe_sb_info1 *info = &ok->slr_sbs.slr_sbs_val[i];
		if (info->psi_id == 10) {
			ck_assert(strcmp(info->psi_path, "/native") == 0);
			overlap_count++;
		}
	}
	ck_assert(overlap_count == 1);
	xdr_free((xdrproc_t)xdr_SB_LIST1res, (char *)&list_res);

	ck_assert(super_block_destroy(native) == 0);
	super_block_put(native);
	ck_assert(super_block_destroy(proxy) == 0);
	super_block_put(proxy);
	fs_test_teardown();
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("probe1_native_scope");
	TCase *tc = tcase_create("synthetic");
	tcase_add_test(tc, test_probe1_native_scope);
	suite_add_tcase(suite, tc);
	return fs_test_run(suite);
}
