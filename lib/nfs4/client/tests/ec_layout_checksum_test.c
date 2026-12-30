/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

/*
 * Unit tests for ec_layout_validate_checksums and the client-side
 * supported-set check.
 *
 * The decode-path call site in mds_layout_get needs a live MDS
 * session to exercise end-to-end; these tests cover the policy
 * function the call site delegates to, against hand-built layouts
 * that simulate what the decoder would have produced.
 */

#include <check.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "nfsv42_xdr.h"
#include "ec_client.h"

/* Build a 2-mirror layout with the given algorithms.  Caller frees. */
static struct ec_layout *make_layout(uint32_t alg_a, uint32_t alg_b)
{
	struct ec_layout *layout = calloc(1, sizeof(*layout));

	if (!layout)
		return NULL;
	layout->el_nmirrors = 2;
	layout->el_mirrors = calloc(2, sizeof(struct ec_mirror));
	if (!layout->el_mirrors) {
		free(layout);
		return NULL;
	}
	layout->el_mirrors[0].em_checksum_algorithm = alg_a;
	layout->el_mirrors[1].em_checksum_algorithm = alg_b;
	return layout;
}

static void free_layout(struct ec_layout *layout)
{
	if (!layout)
		return;
	free(layout->el_mirrors);
	free(layout);
}

START_TEST(test_validate_all_crc32)
{
	struct ec_layout *layout =
		make_layout(CHECKSUM_ALG_CRC32, CHECKSUM_ALG_CRC32);

	ck_assert_ptr_nonnull(layout);
	uint32_t bad = 0xFF;

	ck_assert_int_eq(ec_layout_validate_checksums(layout, &bad), 0);
	/* bad_mirror_out is only written on failure. */
	ck_assert_uint_eq(bad, 0xFF);
	free_layout(layout);
}
END_TEST

START_TEST(test_validate_all_none)
{
	/*
	 * CHECKSUM_ALG_NONE means "server has no policy".  The client
	 * is happy to proceed -- it just won't compute or verify a
	 * checksum.  This is a deliberate hedge against the case where
	 * an SB was provisioned before sb-set-checksum-algorithm ran.
	 */
	struct ec_layout *layout =
		make_layout(CHECKSUM_ALG_NONE, CHECKSUM_ALG_NONE);

	ck_assert_ptr_nonnull(layout);
	ck_assert_int_eq(ec_layout_validate_checksums(layout, NULL), 0);
	free_layout(layout);
}
END_TEST

START_TEST(test_validate_first_mirror_unknown)
{
	struct ec_layout *layout = make_layout(99, CHECKSUM_ALG_CRC32);

	ck_assert_ptr_nonnull(layout);
	uint32_t bad = 0xFF;

	ck_assert_int_eq(ec_layout_validate_checksums(layout, &bad), -ENOTSUP);
	ck_assert_uint_eq(bad, 0);
	free_layout(layout);
}
END_TEST

START_TEST(test_validate_second_mirror_unknown)
{
	struct ec_layout *layout = make_layout(CHECKSUM_ALG_CRC32, 99);

	ck_assert_ptr_nonnull(layout);
	uint32_t bad = 0xFF;

	ck_assert_int_eq(ec_layout_validate_checksums(layout, &bad), -ENOTSUP);
	ck_assert_uint_eq(bad, 1);
	free_layout(layout);
}
END_TEST

START_TEST(test_validate_all_algorithms)
{
	/*
	 * Pin the initial checksum registry as the exact set the common
	 * dispatcher accepts.  Unregistered values stay fail-closed.
	 */
	const uint32_t expect_ok[] = {
		CHECKSUM_ALG_NONE,   CHECKSUM_ALG_CRC32,
		CHECKSUM_ALG_CRC32C, CHECKSUM_ALG_FLETCHER4,
		CHECKSUM_ALG_SHA256, CHECKSUM_ALG_SHA512,
		CHECKSUM_ALG_BLAKE3
	};

	for (size_t i = 0; i < sizeof(expect_ok) / sizeof(expect_ok[0]); i++) {
		struct ec_layout *layout =
			make_layout(expect_ok[i], expect_ok[i]);

		ck_assert_int_eq(ec_layout_validate_checksums(layout, NULL), 0);
		free_layout(layout);
	}
}
END_TEST

START_TEST(test_validate_null_layout)
{
	/* Defensive: NULL layout and zero-mirror layout are both no-ops. */
	ck_assert_int_eq(ec_layout_validate_checksums(NULL, NULL), 0);

	struct ec_layout empty = { 0 };

	ck_assert_int_eq(ec_layout_validate_checksums(&empty, NULL), 0);
}
END_TEST

START_TEST(test_v2_single_tuple_coupling_selection)
{
	ffv2_device_versions4 versions[2] = { 0 };
	ffv2_device_addr4 addr = { 0 };
	bool trusted = false;

	versions[0].ffv2dv_version = 4;
	versions[0].ffv2dv_minorversion = 2;
	addr.ffv2da_versions.ffv2da_versions_len = 1;
	addr.ffv2da_versions.ffv2da_versions_val = versions;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted), 0);
	ck_assert(!trusted);

	versions[0].ffv2dv_coupling = FFV2_COUPLING_TRUSTED_STATEID;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted), 0);
	ck_assert(trusted);
	versions[0].ffv2dv_coupling |= FFV2_COUPLING_TIGHTLY_COUPLED;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted), 0);
	ck_assert(trusted);

	versions[0].ffv2dv_coupling = FFV2_COUPLING_TIGHTLY_COUPLED;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted),
			 -ENOTSUP);
	versions[0].ffv2dv_coupling = 0x80000000;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted),
			 -ENOTSUP);
	versions[0].ffv2dv_coupling = 0;
	versions[0].ffv2dv_version = 3;
	versions[0].ffv2dv_minorversion = 0;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted),
			 -ENOTSUP);
	versions[0].ffv2dv_version = 4;
	versions[0].ffv2dv_minorversion = 1;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted),
			 -ENOTSUP);
	versions[0].ffv2dv_minorversion = 2;
	addr.ffv2da_versions.ffv2da_versions_len = 2;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted),
			 -ENOTSUP);
	addr.ffv2da_versions.ffv2da_versions_len = 1;
	addr.ffv2da_versions.ffv2da_versions_val = NULL;
	ck_assert_int_eq(ec_v2_single_tuple_coupling(&addr, &trusted),
			 -ENOTSUP);
}
END_TEST

START_TEST(test_v2_device_body_requires_exact_decode)
{
	netaddr4 path = { .na_r_netid = "tcp",
			  .na_r_addr = "127.0.0.1.8.1" };
	ffv2_device_versions4 version = {
		.ffv2dv_version = 4,
		.ffv2dv_minorversion = 2,
		.ffv2dv_coupling = FFV2_COUPLING_TRUSTED_STATEID,
	};
	ffv2_device_addr4 wire = { 0 }, decoded = { 0 };
	XDR xdrs;
	u_long size;
	char *buffer;

	wire.ffv2da_netaddrs.multipath_list4_len = 1;
	wire.ffv2da_netaddrs.multipath_list4_val = &path;
	wire.ffv2da_versions.ffv2da_versions_len = 1;
	wire.ffv2da_versions.ffv2da_versions_val = &version;
	size = xdr_sizeof((xdrproc_t)xdr_ffv2_device_addr4, &wire);
	ck_assert_uint_gt(size, 4);
	buffer = calloc(1, size + 4);
	ck_assert_ptr_nonnull(buffer);
	xdrmem_create(&xdrs, buffer, size, XDR_ENCODE);
	ck_assert(xdr_ffv2_device_addr4(&xdrs, &wire));
	ck_assert_uint_eq(xdr_getpos(&xdrs), size);
	xdr_destroy(&xdrs);
	ck_assert_int_eq(ec_device_addr_decode_body(buffer, size, true,
						      NULL, &decoded), 0);
	ck_assert_uint_eq(decoded.ffv2da_versions.ffv2da_versions_len, 1);
	ck_assert_str_eq(decoded.ffv2da_netaddrs.multipath_list4_val[0]
				.na_r_addr, path.na_r_addr);
	xdr_free((xdrproc_t)xdr_ffv2_device_addr4, (caddr_t)&decoded);
	memset(&decoded, 0, sizeof(decoded));
	decoded.ffv2da_versions.ffv2da_versions_len = 99;
	ck_assert_int_eq(ec_device_addr_decode_body(buffer, size - 4, true,
						      NULL, &decoded), -EIO);
	ck_assert_uint_eq(decoded.ffv2da_versions.ffv2da_versions_len, 99);
	ck_assert_int_eq(ec_device_addr_decode_body(buffer, size + 4, true,
						      NULL, &decoded), -EIO);
	ck_assert_uint_eq(decoded.ffv2da_versions.ffv2da_versions_len, 99);
	free(buffer);
}
END_TEST

START_TEST(test_v1_device_body_requires_exact_decode)
{
	ff_device_versions4 version = { .ffdv_version = 4,
					 .ffdv_minorversion = 2 };
	ff_device_addr4 wire = { 0 }, decoded = { 0 };
	XDR xdrs;
	u_long size;
	char *buffer;

	wire.ffda_versions.ffda_versions_len = 1;
	wire.ffda_versions.ffda_versions_val = &version;
	size = xdr_sizeof((xdrproc_t)xdr_ff_device_addr4, &wire);
	ck_assert_uint_gt(size, 4);
	buffer = calloc(1, size + 4);
	ck_assert_ptr_nonnull(buffer);
	xdrmem_create(&xdrs, buffer, size, XDR_ENCODE);
	ck_assert(xdr_ff_device_addr4(&xdrs, &wire));
	xdr_destroy(&xdrs);
	ck_assert_int_eq(ec_device_addr_decode_body(buffer, size, false,
						      &decoded, NULL), 0);
	ck_assert_uint_eq(decoded.ffda_versions.ffda_versions_len, 1);
	xdr_free((xdrproc_t)xdr_ff_device_addr4, (caddr_t)&decoded);
	memset(&decoded, 0, sizeof(decoded));
	decoded.ffda_versions.ffda_versions_len = 99;
	ck_assert_int_eq(ec_device_addr_decode_body(buffer, size - 4, false,
						      &decoded, NULL), -EIO);
	ck_assert_int_eq(ec_device_addr_decode_body(buffer, size + 4, false,
						      &decoded, NULL), -EIO);
	ck_assert_uint_eq(decoded.ffda_versions.ffda_versions_len, 99);
	free(buffer);
}
END_TEST

struct passthrough_layout_fixture {
	ffv2_layout4 wire;
	ffv2_mirror4 mirrors[2];
	ffv2_stripes4 stripes[2];
	ffv2_data_server4 servers[2];
	ffv2_file_info4 infos[2];
	char handles[2][4];
};

static void make_passthrough_layout(struct passthrough_layout_fixture *f,
				    uint32_t count)
{
	memset(f, 0, sizeof(*f));
	f->wire.ffv2l_mirrors.ffv2l_mirrors_len = count;
	f->wire.ffv2l_mirrors.ffv2l_mirrors_val = f->mirrors;
	for (uint32_t i = 0; i < count; i++) {
		ffv2_mirror4 *m = &f->mirrors[i];
		ffv2_data_server4 *ds = &f->servers[i];
		ffv2_file_info4 *fi = &f->infos[i];
		ffv2_data_protection4 *p =
			&m->ffv2m_encoding_type_data
			  .ffv2_encoding_type_data4_u
			  .ffv2etd_passthrough_protection;

		m->ffv2m_encoding_type_data.ffv2etd_encoding =
			FFV2_ENCODING_PASSTHROUGH;
		p->ffv2dp_data = 1;
		p->ffv2dp_parity = count - 1;
		m->ffv2m_striping = FFV2_STRIPING_DENSE;
		m->ffv2m_striping_unit_size = 4096;
		m->ffv2m_checksum_algorithm = i ? CHECKSUM_ALG_SHA256 :
			CHECKSUM_ALG_CRC32;
		m->ffv2m_client_id = 123 + i;
		m->ffv2m_stripes.ffv2m_stripes_len = 1;
		m->ffv2m_stripes.ffv2m_stripes_val = &f->stripes[i];
		f->stripes[i].ffv2s_data_servers.ffv2s_data_servers_len = 1;
		f->stripes[i].ffv2s_data_servers.ffv2s_data_servers_val = ds;
		memset(ds->ffv2ds_deviceid, i + 1, sizeof(deviceid4));
		ds->ffv2ds_flags = FFV2_DS_FLAGS_ACTIVE;
		ds->ffv2ds_file_info.ffv2ds_file_info_len = 1;
		ds->ffv2ds_file_info.ffv2ds_file_info_val = fi;
		f->handles[i][0] = 'f';
		f->handles[i][1] = 'h';
		f->handles[i][2] = '0' + i;
		fi->ffv2fi_fh_vers.nfs_fh4_len = 3;
		fi->ffv2fi_fh_vers.nfs_fh4_val = f->handles[i];
		ds->ffv2ds_user.utf8string_val = "1000";
		ds->ffv2ds_user.utf8string_len = 4;
		ds->ffv2ds_group.utf8string_val = "2000";
		ds->ffv2ds_group.utf8string_len = 4;
	}
}

static void make_replicated_layout(struct passthrough_layout_fixture *f,
				   uint32_t count)
{
	make_passthrough_layout(f, count);
	for (uint32_t i = 0; i < count; i++) {
		ffv2_mirror4 *m = &f->mirrors[i];
		ffv2_data_protection4 *p =
			&m->ffv2m_encoding_type_data
			  .ffv2_encoding_type_data4_u
			  .ffv2etd_replicated_protection;

		m->ffv2m_encoding_type_data.ffv2etd_encoding =
			FFV2_ENCODING_REPLICATED;
		p->ffv2dp_data = count;
		p->ffv2dp_parity = 0;
		f->infos[i].ffv2fi_stateid.seqid = 100 + i;
	}
}

START_TEST(test_v2_replicated_mirrors_roundtrip)
{
	struct passthrough_layout_fixture f;
	ffv2_layout4 decoded = { 0 };
	struct ec_layout layout = { 0 };
	XDR xdrs;
	u_long size;
	char *buffer;

	make_replicated_layout(&f, 2);
	size = xdr_sizeof((xdrproc_t)xdr_ffv2_layout4, &f.wire);
	buffer = calloc(1, size);
	ck_assert_ptr_nonnull(buffer);
	xdrmem_create(&xdrs, buffer, size, XDR_ENCODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &f.wire));
	xdr_destroy(&xdrs);
	xdrmem_create(&xdrs, buffer, size, XDR_DECODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &decoded));
	xdr_destroy(&xdrs);
	ck_assert_int_eq(ec_layout_decode_ffv2(&decoded, &layout), 0);
	ck_assert_uint_eq(layout.el_coding_type, FFV2_ENCODING_REPLICATED);
	ck_assert_uint_eq(layout.el_k, 2);
	ck_assert_uint_eq(layout.el_m, 0);
	ck_assert_uint_eq(layout.el_nlayout_mirrors, 2);
	ck_assert_uint_eq(layout.el_nmirrors, 2);
	ck_assert_uint_eq(layout.el_mirrors[0].em_deviceid[0], 1);
	ck_assert_uint_eq(layout.el_mirrors[1].em_deviceid[0], 2);
	ck_assert_uint_eq(layout.el_mirrors[1].em_checksum_algorithm,
			  CHECKSUM_ALG_SHA256);
	ck_assert_uint_eq(layout.el_mirrors[1].em_client_id, 124);
	ck_assert_uint_eq(layout.el_mirrors[1].em_data_stateid.seqid, 101);
	ck_assert_uint_eq(layout.el_mirrors[1].em_fh[2], '1');
	free(layout.el_mirrors);
	xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&decoded);
	free(buffer);
}
END_TEST

START_TEST(test_v2_layout_body_requires_exact_decode)
{
	struct passthrough_layout_fixture f;
	ffv2_layout4 decoded = { 0 };
	XDR xdrs;
	u_long size;
	char *buffer;

	make_replicated_layout(&f, 2);
	size = xdr_sizeof((xdrproc_t)xdr_ffv2_layout4, &f.wire);
	ck_assert_uint_gt(size, 4);
	buffer = calloc(1, size + 4);
	ck_assert_ptr_nonnull(buffer);
	xdrmem_create(&xdrs, buffer, size, XDR_ENCODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &f.wire));
	ck_assert_uint_eq(xdr_getpos(&xdrs), size);
	xdr_destroy(&xdrs);

	ck_assert_int_eq(ec_layout_decode_ffv2_body(buffer, size, &decoded),
			 0);
	ck_assert_uint_eq(decoded.ffv2l_mirrors.ffv2l_mirrors_len, 2);
	xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&decoded);
	memset(&decoded, 0, sizeof(decoded));
	decoded.ffv2l_flags = 0x12345678;
	ck_assert_int_eq(ec_layout_decode_ffv2_body(buffer, size - 4,
						   &decoded), -EIO);
	ck_assert_uint_eq(decoded.ffv2l_flags, 0x12345678);
	ck_assert_int_eq(ec_layout_decode_ffv2_body(buffer, size + 4,
						   &decoded), -EIO);
	ck_assert_uint_eq(decoded.ffv2l_flags, 0x12345678);
	ck_assert_int_eq(ec_layout_decode_ffv2_body(buffer, 65537,
						   &decoded), -EINVAL);
	ck_assert_uint_eq(decoded.ffv2l_flags, 0x12345678);
	free(buffer);
}
END_TEST

START_TEST(test_v2_io_error_blocks_empty_return)
{
	struct ec_layout layout = { .el_layout_type = LAYOUT4_FLEX_FILES_V2 };

	ec_layout_note_io_error(&layout, NFS4ERR_BAD_STATEID,
				OP_CHUNK_WRITE);
	ec_layout_note_io_error(&layout, NFS4ERR_IO, OP_LAYOUTGET);
	ck_assert(!layout.el_io_error_pending);
	ec_layout_note_io_error(&layout, NFS4ERR_IO, OP_READ);
	ck_assert(layout.el_io_error_pending);
	/* The refusal precedes compound construction or any RPC send. */
	ck_assert_int_eq(mds_layout_return(NULL, NULL, NULL, &layout),
			 -EOPNOTSUPP);

	memset(&layout, 0, sizeof(layout));
	layout.el_layout_type = LAYOUT4_FLEX_FILES;
	ec_layout_note_io_error(&layout, NFS4ERR_IO, OP_READ);
	ck_assert(!layout.el_io_error_pending);
}
END_TEST

START_TEST(test_v2_replicated_shape_refusal)
{
	struct passthrough_layout_fixture f;
	struct ec_layout layout = { 0 };

	make_replicated_layout(&f, 2);
	f.stripes[1].ffv2s_data_servers.ffv2s_data_servers_len = 2;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), -EINVAL);
	ck_assert_ptr_null(layout.el_mirrors);
	make_replicated_layout(&f, 2);
	f.mirrors[1].ffv2m_encoding_type_data
		.ffv2_encoding_type_data4_u
		.ffv2etd_replicated_protection.ffv2dp_data = 1;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), -EINVAL);
	ck_assert_ptr_null(layout.el_mirrors);
	make_replicated_layout(&f, 2);
	f.mirrors[1].ffv2m_striping_unit_size = 8192;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), -EINVAL);
	ck_assert_ptr_null(layout.el_mirrors);
}
END_TEST

START_TEST(test_v2_passthrough_mirrors_roundtrip)
{
	struct passthrough_layout_fixture f;
	ffv2_layout4 decoded = { 0 };
	struct ec_layout layout = { 0 };
	XDR xdrs;
	u_long size;
	char *buffer;

	make_passthrough_layout(&f, 2);
	f.wire.ffv2l_flags = FFV2_FLAGS_NO_IO_THRU_MDS |
		FFV2_FLAGS_WRITE_ONE_MIRROR;
	size = xdr_sizeof((xdrproc_t)xdr_ffv2_layout4, &f.wire);
	buffer = calloc(1, size);
	ck_assert_ptr_nonnull(buffer);
	xdrmem_create(&xdrs, buffer, size, XDR_ENCODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &f.wire));
	xdr_destroy(&xdrs);
	xdrmem_create(&xdrs, buffer, size, XDR_DECODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &decoded));
	xdr_destroy(&xdrs);
	ck_assert_int_eq(ec_layout_decode_ffv2(&decoded, &layout), 0);
	ck_assert_uint_eq(layout.el_flags, f.wire.ffv2l_flags);
	ck_assert_uint_eq(layout.el_coding_type, FFV2_ENCODING_PASSTHROUGH);
	ck_assert_uint_eq(layout.el_k, 1);
	ck_assert_uint_eq(layout.el_m, 1);
	ck_assert_uint_eq(layout.el_nlayout_mirrors, 2);
	ck_assert_uint_eq(layout.el_nmirrors, 2);
	ck_assert_uint_eq(layout.el_mirrors[0].em_deviceid[0], 1);
	ck_assert_uint_eq(layout.el_mirrors[1].em_deviceid[0], 2);
	ck_assert_uint_eq(layout.el_mirrors[0].em_checksum_algorithm,
			  CHECKSUM_ALG_CRC32);
	ck_assert_uint_eq(layout.el_mirrors[1].em_checksum_algorithm,
			  CHECKSUM_ALG_SHA256);
	ck_assert_uint_eq(layout.el_mirrors[1].em_client_id, 124);
	ck_assert_uint_eq(layout.el_mirrors[1].em_fh[2], '1');
	ck_assert_uint_eq(layout.el_mirrors[1].em_uid, 1000);
	ck_assert(layout.el_mirrors[0].em_synthetic_ids_valid);
	ck_assert(layout.el_mirrors[1].em_synthetic_ids_valid);
	free(layout.el_mirrors);
	xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&decoded);
	free(buffer);
}
END_TEST

START_TEST(test_v2_synthetic_ids_require_exact_decimal)
{
	struct passthrough_layout_fixture f;
	struct ec_layout layout = { 0 };

	make_passthrough_layout(&f, 2);
	f.servers[1].ffv2ds_user.utf8string_val = "0";
	f.servers[1].ffv2ds_user.utf8string_len = 1;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), 0);
	ck_assert(layout.el_mirrors[1].em_synthetic_ids_valid);
	ck_assert_uint_eq(layout.el_mirrors[1].em_uid, 0);
	ec_layout_free(&layout);

	make_passthrough_layout(&f, 2);
	f.servers[1].ffv2ds_user.utf8string_val = "00";
	f.servers[1].ffv2ds_user.utf8string_len = 2;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), 0);
	ck_assert(!layout.el_mirrors[1].em_synthetic_ids_valid);
	ec_layout_free(&layout);

	make_passthrough_layout(&f, 2);
	f.servers[1].ffv2ds_user.utf8string_val = "1025bad";
	f.servers[1].ffv2ds_user.utf8string_len = 7;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), 0);
	ck_assert(layout.el_mirrors[0].em_synthetic_ids_valid);
	ck_assert(!layout.el_mirrors[1].em_synthetic_ids_valid);
	ec_layout_free(&layout);

	make_passthrough_layout(&f, 2);
	f.servers[1].ffv2ds_group.utf8string_val = "4294967296";
	f.servers[1].ffv2ds_group.utf8string_len = 10;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), 0);
	ck_assert(!layout.el_mirrors[1].em_synthetic_ids_valid);
	ec_layout_free(&layout);
}
END_TEST

START_TEST(test_v2_passthrough_shape_refusal)
{
	struct passthrough_layout_fixture f;
	struct ec_layout layout = { 0 };

	make_passthrough_layout(&f, 2);
	f.stripes[1].ffv2s_data_servers.ffv2s_data_servers_len = 2;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), -EINVAL);
	ck_assert_ptr_null(layout.el_mirrors);
	f.stripes[1].ffv2s_data_servers.ffv2s_data_servers_len = 1;
	f.mirrors[1].ffv2m_encoding_type_data
		.ffv2_encoding_type_data4_u
		.ffv2etd_passthrough_protection.ffv2dp_parity = 0;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), -EINVAL);
	ck_assert_ptr_null(layout.el_mirrors);
	make_passthrough_layout(&f, 2);
	f.mirrors[1].ffv2m_striping = FFV2_STRIPING_SPARSE;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), -EINVAL);
	ck_assert_ptr_null(layout.el_mirrors);
	make_passthrough_layout(&f, 2);
	f.servers[1].ffv2ds_file_info.ffv2ds_file_info_val = NULL;
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), 0);
	ck_assert(!layout.el_mirrors[1].em_data_stateid_present);
	free(layout.el_mirrors);
	layout.el_mirrors = NULL;
	make_passthrough_layout(&f, 1);
	ck_assert_int_eq(ec_layout_decode_ffv2(&f.wire, &layout), 0);
	ck_assert_uint_eq(layout.el_nmirrors, 1);
	ck_assert_uint_eq(layout.el_m, 0);
	free(layout.el_mirrors);
}
END_TEST

static Suite *ec_layout_checksum_suite(void)
{
	Suite *s = suite_create("ec_layout_validate_checksums");
	TCase *tc = tcase_create("validate");

	tcase_add_test(tc, test_validate_all_crc32);
	tcase_add_test(tc, test_validate_all_none);
	tcase_add_test(tc, test_validate_first_mirror_unknown);
	tcase_add_test(tc, test_validate_second_mirror_unknown);
	tcase_add_test(tc, test_validate_all_algorithms);
	tcase_add_test(tc, test_validate_null_layout);
	tcase_add_test(tc, test_v2_single_tuple_coupling_selection);
	tcase_add_test(tc, test_v2_device_body_requires_exact_decode);
	tcase_add_test(tc, test_v1_device_body_requires_exact_decode);
	tcase_add_test(tc, test_v2_passthrough_mirrors_roundtrip);
	tcase_add_test(tc, test_v2_synthetic_ids_require_exact_decimal);
	tcase_add_test(tc, test_v2_passthrough_shape_refusal);
	tcase_add_test(tc, test_v2_replicated_mirrors_roundtrip);
	tcase_add_test(tc, test_v2_layout_body_requires_exact_decode);
	tcase_add_test(tc, test_v2_io_error_blocks_empty_return);
	tcase_add_test(tc, test_v2_replicated_shape_refusal);
	suite_add_tcase(s, tc);
	return s;
}

int main(void)
{
	int failed;
	SRunner *sr = srunner_create(ec_layout_checksum_suite());

	srunner_run_all(sr, CK_NORMAL);
	failed = srunner_ntests_failed(sr);
	srunner_free(sr);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
