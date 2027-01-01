/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

/* The real public plain_read route and resolver, with only external
 * MDS/DS/session boundaries replaced by deterministic offline receipts. */

#include <check.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ec_client.h"

enum route_mode {
	ROUTE_SUCCESS,
	ROUTE_INACTIVE_FIRST,
	ROUTE_INACTIVE_ALL,
	ROUTE_DEVICE_FAIL_FIRST,
	ROUTE_DUPLICATE_HOST,
	ROUTE_CONNECT_FAIL_FIRST,
	ROUTE_CONNECT_FAIL_ALL,
	ROUTE_RESOURCE_FAIL,
	ROUTE_LAYOUTRETURN_ERROR,
	ROUTE_WRONG_ENCODING,
	ROUTE_SHORT_NON_EOF,
	ROUTE_ZERO_NON_EOF,
	ROUTE_ZERO_STALLED_FIRST,
	ROUTE_ZERO_STALLED_ALL,
	ROUTE_EOF_NORMAL,
	ROUTE_EOF_CONFLICT,
	ROUTE_EOF_CHANGED,
};

static enum route_mode g_mode;
static struct mds_session g_mds;
static char g_mds_fh = 0x5A;
static unsigned int g_open, g_layout, g_device, g_connect, g_destroy;
static unsigned int g_size, g_read, g_error, g_return, g_close;
static unsigned int g_error_mirror;
static unsigned int g_read_mirror;

int __wrap_mds_file_open(struct mds_session *ms, const char *path,
			 struct mds_file *mf,
			 const ffv2_layouthint4 *hint)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_str_eq(path, "fixture");
	ck_assert_ptr_null(hint);
	memset(mf, 0, sizeof(*mf));
	mf->mf_fh.nfs_fh4_val = &g_mds_fh;
	mf->mf_fh.nfs_fh4_len = 1;
	g_open++;
	return 0;
}

int __wrap_mds_layout_get(struct mds_session *ms, struct mds_file *mf,
			  layoutiomode4 iomode, layouttype4 type,
			  const struct authunix_parms *creds,
			  struct ec_layout *layout)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_ptr_eq(mf->mf_fh.nfs_fh4_val, &g_mds_fh);
	ck_assert_int_eq(iomode, LAYOUTIOMODE4_READ);
	ck_assert_int_eq(type, LAYOUT4_FLEX_FILES_V2);
	ck_assert_ptr_null(creds);
	memset(layout, 0, sizeof(*layout));
	layout->el_layout_type = type;
	layout->el_coding_type = g_mode == ROUTE_WRONG_ENCODING ?
		FFV2_ENCODING_REPLICATED : FFV2_ENCODING_PASSTHROUGH;
	layout->el_nmirrors = 2;
	layout->el_nlayout_mirrors = 2;
	layout->el_mirrors = calloc(2, sizeof(*layout->el_mirrors));
	ck_assert_ptr_nonnull(layout->el_mirrors);
	for (unsigned int i = 0; i < 2; i++) {
		struct ec_mirror *em = &layout->el_mirrors[i];

		em->em_deviceid[0] = i + 1;
		em->em_flags = (g_mode == ROUTE_INACTIVE_FIRST && !i) ||
			g_mode == ROUTE_INACTIVE_ALL ?
			FFV2_DS_FLAGS_UNAVAILABLE : FFV2_DS_FLAGS_ACTIVE;
		em->em_fh[0] = 0x50 + i;
		em->em_fh_len = 1;
		em->em_data_stateid_present = true;
		em->em_synthetic_ids_valid = true;
		em->em_uid = 1024 + i;
		em->em_gid = 1024 + i;
		if (!i) {
			em->em_data_stateid.seqid = 0x1234;
			em->em_data_stateid.other[0] = 1;
		}
	}
	g_layout++;
	return 0;
}

int __wrap_mds_getdeviceinfo(struct mds_session *ms, const deviceid4 devid,
			      layouttype4 type, struct ec_device *dev)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_int_eq(type, LAYOUT4_FLEX_FILES_V2);
	ck_assert(devid[0] == 1 || devid[0] == 2);
	memset(dev, 0, sizeof(*dev));
	dev->ed_host[0] = g_mode == ROUTE_DUPLICATE_HOST ?
		'b' : 'a' + devid[0];
	dev->ed_port = 2049;
	dev->ed_tight_coupled = devid[0] == 1;
	g_device++;
	if (g_mode == ROUTE_DEVICE_FAIL_FIRST && devid[0] == 1)
		return -EIO;
	return 0;
}

int __wrap_mds_session_create(struct mds_session *ms,
			      const char *host)
{
	unsigned int mirror = host[0] == 'b' ? 0 : 1;

	ck_assert_ptr_nonnull(ms);
	ck_assert(host[1] == ':' && host[2] == '2');
	g_connect++;
	if (g_mode == ROUTE_RESOURCE_FAIL)
		return -ENOMEM;
	if (g_mode == ROUTE_CONNECT_FAIL_ALL ||
	    (g_mode == ROUTE_CONNECT_FAIL_FIRST && !mirror))
		return -ECONNREFUSED;
	return 0;
}

void __wrap_mds_session_destroy(struct mds_session *ms)
{
	ck_assert_ptr_nonnull(ms);
	g_destroy++;
}

int __wrap_mds_file_get_change_size(struct mds_session *ms,
				     struct mds_file *mf,
				     uint64_t *change_out,
				     uint64_t *size_out)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_ptr_eq(mf->mf_fh.nfs_fh4_val, &g_mds_fh);
	*change_out = g_mode == ROUTE_EOF_CHANGED && g_size ? 8 : 7;
	*size_out = g_mode == ROUTE_EOF_NORMAL ? 2 : 4;
	g_size++;
	return 0;
}

int __wrap_ds_v42_plain_read_once(struct mds_session *ds,
				   const uint8_t *fh, uint32_t fh_len,
				   const stateid4 *stateid,
				   uint64_t offset, uint8_t *data,
				   uint32_t len, uint32_t *nread,
				   bool *eof,
				   const struct authunix_parms *creds)
{
	unsigned int mirror = fh[0] == 0x50 ? 0 : 1;

	ck_assert_ptr_nonnull(ds);
	ck_assert_uint_eq(fh_len, 1);
	ck_assert_uint_eq(offset,
		g_mode == ROUTE_SHORT_NON_EOF && g_read == 1 ? 2 : 0);
	ck_assert_uint_eq(len,
		g_mode == ROUTE_SHORT_NON_EOF && g_read == 1 ? 2 : 4);
	ck_assert_uint_eq(stateid->seqid, mirror ? 0 : 0x1234);
	if (mirror) {
		ck_assert_ptr_nonnull(creds);
		ck_assert_uint_eq(creds->aup_uid, 1025);
		ck_assert_uint_eq(creds->aup_gid, 1025);
	} else {
		ck_assert_ptr_null(creds);
	}
	if (!mirror && !g_read &&
	    (g_mode == ROUTE_SHORT_NON_EOF ||
	     g_mode == ROUTE_EOF_NORMAL ||
	     g_mode == ROUTE_EOF_CONFLICT ||
	     g_mode == ROUTE_EOF_CHANGED)) {
		memset(data, 0x41, 2);
		*nread = 2;
		*eof = g_mode != ROUTE_SHORT_NON_EOF;
	} else if ((!mirror && !g_read && g_mode == ROUTE_ZERO_NON_EOF) ||
		   ((g_mode == ROUTE_ZERO_STALLED_FIRST && !mirror) ||
		    g_mode == ROUTE_ZERO_STALLED_ALL)) {
		*nread = 0;
		*eof = false;
	} else {
		memset(data, 0x41 + mirror, len);
		*nread = len;
		*eof = false;
	}
	g_read_mirror = mirror;
	g_read++;
	return 0;
}

int __wrap_mds_layout_error(struct mds_session *ms, struct mds_file *mf,
			    struct ec_layout *layout, uint32_t mirror,
			    nfsstat4 status, nfs_opnum4 op)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_ptr_eq(mf->mf_fh.nfs_fh4_val, &g_mds_fh);
	ck_assert_uint_eq(layout->el_nmirrors, 2);
	ck_assert_int_eq(status, NFS4ERR_IO);
	ck_assert_int_eq(op, OP_READ);
	g_error_mirror = mirror;
	g_error++;
	return 0;
}

int __wrap_mds_layout_return(struct mds_session *ms, struct mds_file *mf,
			     const struct authunix_parms *creds,
			     struct ec_layout *layout)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_ptr_eq(mf->mf_fh.nfs_fh4_val, &g_mds_fh);
	ck_assert_ptr_null(creds);
	ck_assert_uint_eq(layout->el_nmirrors, 2);
	g_return++;
	return g_mode == ROUTE_LAYOUTRETURN_ERROR ? -EIO : 0;
}

int __wrap_mds_file_close(struct mds_session *ms, struct mds_file *mf)
{
	ck_assert_ptr_eq(ms, &g_mds);
	ck_assert_ptr_eq(mf->mf_fh.nfs_fh4_val, &g_mds_fh);
	g_close++;
	return 0;
}

static void route_setup(void)
{
	memset(&g_mds, 0, sizeof(g_mds));
	g_mode = ROUTE_SUCCESS;
	g_open = g_layout = g_device = g_connect = g_destroy = 0;
	g_size = g_read = g_error = g_return = g_close = 0;
	g_error_mirror = g_read_mirror = UINT32_MAX;
}

static void route_teardown(void) { }

START_TEST(test_v2_plain_read_success_route)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x41);
	ck_assert_uint_eq(g_read_mirror, 0);
	ck_assert_uint_eq(g_open, 1);
	ck_assert_uint_eq(g_layout, 1);
	ck_assert_uint_eq(g_device, 2);
	ck_assert_uint_eq(g_connect, 2);
	ck_assert_uint_eq(g_destroy, 2);
	ck_assert_uint_eq(g_size, 1);
	ck_assert_uint_eq(g_read, 1);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_skips_inactive_copy)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_INACTIVE_FIRST;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x42);
	ck_assert_uint_eq(g_device, 1);
	ck_assert_uint_eq(g_connect, 1);
	ck_assert_uint_eq(g_destroy, 1);
	ck_assert_uint_eq(g_read_mirror, 1);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_refuses_all_inactive_copies)
{
	uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
	size_t out_len = 99;

	g_mode = ROUTE_INACTIVE_ALL;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), -ENODATA);
	ck_assert_uint_eq(out_len, 99);
	ck_assert_uint_eq(data[0], 0xA5);
	ck_assert_uint_eq(g_device, 0);
	ck_assert_uint_eq(g_connect, 0);
	ck_assert_uint_eq(g_read, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_survives_first_deviceinfo_failure)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_DEVICE_FAIL_FIRST;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x42);
	ck_assert_uint_eq(g_device, 2);
	ck_assert_uint_eq(g_connect, 1);
	ck_assert_uint_eq(g_destroy, 1);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_read_mirror, 1);
}
END_TEST

START_TEST(test_v2_plain_read_deduplicates_shared_session)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_DUPLICATE_HOST;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x41);
	ck_assert_uint_eq(g_device, 2);
	ck_assert_uint_eq(g_connect, 1);
	ck_assert_uint_eq(g_destroy, 1);
	ck_assert_uint_eq(g_read, 1);
}
END_TEST

START_TEST(test_v2_plain_read_survives_first_connection_failure)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_CONNECT_FAIL_FIRST;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x42);
	ck_assert_uint_eq(g_device, 2);
	ck_assert_uint_eq(g_connect, 2);
	ck_assert_uint_eq(g_destroy, 1);
	ck_assert_uint_eq(g_error, 1);
	ck_assert_uint_eq(g_error_mirror, 0);
	ck_assert_uint_eq(g_read_mirror, 1);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_stops_when_all_connections_fail)
{
	uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
	size_t out_len = 99;

	g_mode = ROUTE_CONNECT_FAIL_ALL;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), -ECONNREFUSED);
	ck_assert_uint_eq(out_len, 99);
	ck_assert_uint_eq(data[0], 0xA5);
	ck_assert_uint_eq(g_device, 2);
	ck_assert_uint_eq(g_connect, 2);
	ck_assert_uint_eq(g_destroy, 0);
	ck_assert_uint_eq(g_size, 0);
	ck_assert_uint_eq(g_read, 0);
	ck_assert_uint_eq(g_error, 2);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_stops_on_resource_failure)
{
	uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
	size_t out_len = 99;

	g_mode = ROUTE_RESOURCE_FAIL;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), -ENOMEM);
	ck_assert_uint_eq(out_len, 99);
	ck_assert_uint_eq(data[0], 0xA5);
	ck_assert_uint_eq(g_device, 1);
	ck_assert_uint_eq(g_connect, 1);
	ck_assert_uint_eq(g_destroy, 0);
	ck_assert_uint_eq(g_read, 0);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_cleanup_failure_hides_output)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_LAYOUTRETURN_ERROR;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), -EIO);
	ck_assert_uint_eq(out_len, 99);
	ck_assert_uint_eq(g_read, 1);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_keeps_encoded_gate)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_WRONG_ENCODING;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), -EOPNOTSUPP);
	ck_assert_uint_eq(out_len, 99);
	ck_assert_uint_eq(g_device, 0);
	ck_assert_uint_eq(g_connect, 0);
	ck_assert_uint_eq(g_read, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_continues_short_non_eof)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_SHORT_NON_EOF;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0x41);
	ck_assert_uint_eq(g_read, 2);
	ck_assert_uint_eq(g_read_mirror, 0);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_size, 1);
}
END_TEST

START_TEST(test_v2_plain_read_continues_zero_non_eof)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_ZERO_NON_EOF;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x41);
	ck_assert_uint_eq(g_read, 2);
	ck_assert_uint_eq(g_read_mirror, 0);
	ck_assert_uint_eq(g_error, 0);
}
END_TEST

START_TEST(test_v2_plain_read_tries_copy_after_zero_stall)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_ZERO_STALLED_FIRST;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, sizeof(data));
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0x42);
	ck_assert_uint_eq(g_read, 4);
	ck_assert_uint_eq(g_read_mirror, 1);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_all_zero_stalls_are_retryable)
{
	uint8_t data[4] = { 0xA5, 0xA5, 0xA5, 0xA5 };
	size_t out_len = 99;

	g_mode = ROUTE_ZERO_STALLED_ALL;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), -EAGAIN);
	ck_assert_uint_eq(out_len, 99);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0xA5);
	ck_assert_uint_eq(g_read, 6);
	ck_assert_uint_eq(g_error, 0);
	ck_assert_uint_eq(g_return, 1);
	ck_assert_uint_eq(g_close, 1);
}
END_TEST

START_TEST(test_v2_plain_read_accepts_consistent_eof)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_EOF_NORMAL;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 2);
	ck_assert_uint_eq(data[0], 0x41);
	ck_assert_uint_eq(data[1], 0x41);
	ck_assert_uint_eq(g_read, 1);
	ck_assert_uint_eq(g_size, 2);
	ck_assert_uint_eq(g_error, 0);
}
END_TEST

START_TEST(test_v2_plain_read_retries_conflicting_eof)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_EOF_CONFLICT;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	for (size_t i = 0; i < sizeof(data); i++)
		ck_assert_uint_eq(data[i], 0x42);
	ck_assert_uint_eq(g_read, 2);
	ck_assert_uint_eq(g_read_mirror, 1);
	ck_assert_uint_eq(g_size, 2);
	ck_assert_uint_eq(g_error, 1);
	ck_assert_uint_eq(g_error_mirror, 0);
}
END_TEST

START_TEST(test_v2_plain_read_refreshes_changed_eof_view)
{
	uint8_t data[4] = { 0 };
	size_t out_len = 99;

	g_mode = ROUTE_EOF_CHANGED;
	ck_assert_int_eq(plain_read(&g_mds, "fixture", data,
				     sizeof(data), &out_len,
				     LAYOUT4_FLEX_FILES_V2), 0);
	ck_assert_uint_eq(out_len, 4);
	ck_assert_uint_eq(data[0], 0x42);
	ck_assert_uint_eq(g_read, 2);
	ck_assert_uint_eq(g_read_mirror, 1);
	ck_assert_uint_eq(g_size, 2);
	ck_assert_uint_eq(g_error, 0);
}
END_TEST

static Suite *route_suite(void)
{
	Suite *suite = suite_create("ffv2_passthrough_read_route");
	TCase *tc = tcase_create("offline");

	tcase_add_checked_fixture(tc, route_setup, route_teardown);
	tcase_add_test(tc, test_v2_plain_read_success_route);
	tcase_add_test(tc, test_v2_plain_read_skips_inactive_copy);
	tcase_add_test(tc, test_v2_plain_read_refuses_all_inactive_copies);
	tcase_add_test(tc, test_v2_plain_read_survives_first_deviceinfo_failure);
	tcase_add_test(tc, test_v2_plain_read_deduplicates_shared_session);
	tcase_add_test(tc, test_v2_plain_read_survives_first_connection_failure);
	tcase_add_test(tc, test_v2_plain_read_stops_when_all_connections_fail);
	tcase_add_test(tc, test_v2_plain_read_stops_on_resource_failure);
	tcase_add_test(tc, test_v2_plain_read_cleanup_failure_hides_output);
	tcase_add_test(tc, test_v2_plain_read_keeps_encoded_gate);
	tcase_add_test(tc, test_v2_plain_read_continues_short_non_eof);
	tcase_add_test(tc, test_v2_plain_read_continues_zero_non_eof);
	tcase_add_test(tc, test_v2_plain_read_tries_copy_after_zero_stall);
	tcase_add_test(tc, test_v2_plain_read_all_zero_stalls_are_retryable);
	tcase_add_test(tc, test_v2_plain_read_accepts_consistent_eof);
	tcase_add_test(tc, test_v2_plain_read_retries_conflicting_eof);
	tcase_add_test(tc, test_v2_plain_read_refreshes_changed_eof_view);
	suite_add_tcase(suite, tc);
	return suite;
}

int main(void)
{
	Suite *suite = route_suite();
	SRunner *runner = srunner_create(suite);
	int failures;

	srunner_run_all(runner, CK_NORMAL);
	failures = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
