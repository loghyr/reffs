/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * default_coding_dispatch_test.c -- unit tests for the LAYOUTGET
 * dispatch helpers for per-export default coding.
 *
 * These exercise the two pure helpers
 * (default_coding_resolve_target and
 * default_coding_resolve_segment) directly, without spinning up
 * the full LAYOUTGET integration fixture (compound +
 * super_block + dstores + runway).  The helpers contain the
 * runway target drives k/m; reject NFS4ERR_LAYOUTUNAVAILABLE on a
 * short runway instead of silently degrading geometry -- so
 * unit-testing them in
 * isolation gives high-confidence coverage of the bug-fix
 * site.
 *
 * The end-to-end LAYOUTGET-issues-ffm_coding_type behaviour
 * is exercised by step 10's bench (functional test in the
 * design's "Functional tests" section).
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <check.h>

#include "nfsv42_xdr.h"
#include "nfs4/v4_issued_layout.h"
#include "reffs/coding_spec.h"
#include "reffs/layout_segment.h"
#include "libreffs_test.h"

/*
 * Forward decls of the helpers under test.  These are defined
 * non-static in lib/nfs4/server/layout.c; we declare them here
 * rather than spinning up a private test header for two
 * symbols.  Keep in sync with the layout.c definitions.
 */
uint32_t default_coding_resolve_target(const struct reffs_coding_spec *coding,
				       layouttype4 layout_type, uint32_t nds,
				       uint32_t ss_layout_width);

int default_coding_resolve_segment(const struct reffs_coding_spec *coding,
				   uint32_t nfiles, uint16_t *out_k,
				   uint16_t *out_m,
				   uint32_t *out_encoding_type);

bool ffv2_new_layout_stripe_unit_valid(uint32_t layout_type,
				       uint32_t configured_unit,
				       const struct reffs_coding_spec *coding);

nfsstat4 layoutget_build_v2(struct layout_segment *seg,
			    uint32_t ffv2m_coding_type, uint32_t writer_id,
			    const stateid4 *layout_stateid, char **out_body,
			    u_long *out_size);

/* ------------------------------------------------------------------ */
/* default_coding_resolve_target                                       */
/* ------------------------------------------------------------------ */

/*
 * File layouts always return nds regardless of the sb's default
 * coding -- file layout is single-DS-per-layout, no mirroring.
 */
START_TEST(test_target_file_layout_returns_nds)
{
	struct reffs_coding_spec rs = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 4,
		.cs_m = 2,
	};

	/* nds=7, ss_layout_width=10: file layouts use nds, not k+m. */
	ck_assert_uint_eq(default_coding_resolve_target(
				  &rs, LAYOUT4_NFSV4_1_FILES, 7, 10),
			  7);
}
END_TEST

/*
 * Flex files with explicit default_coding: target = k + m,
 * NOT ss_layout_width.  This is the headline behaviour change
 * for per-export encoding selection.
 */
START_TEST(test_target_flex_files_uses_k_plus_m)
{
	struct reffs_coding_spec rs = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 4,
		.cs_m = 2,
	};

	/* ss_layout_width=10 must NOT be used when default_coding is set. */
	ck_assert_uint_eq(default_coding_resolve_target(
				  &rs, LAYOUT4_FLEX_FILES_V2, 20, 10),
			  6);
}
END_TEST

/*
 * Flex files with NO default_coding (legacy / unset): target =
 * ss_layout_width.  Preserves today's behaviour for exports
 * that haven't been migrated to the new per-export config.
 */
START_TEST(test_target_flex_files_unset_uses_layout_width)
{
	struct reffs_coding_spec unset = { 0, 0, 0 };

	ck_assert_uint_eq(default_coding_resolve_target(
				  &unset, LAYOUT4_FLEX_FILES_V2, 20, 10),
			  10);
}
END_TEST

/*
 * Flex files, no default_coding, ss_layout_width = 0:
 * REFFS_LAYOUT_WIDTH_DEFAULT fallback.  Captures the existing
 * "REFFS_LAYOUT_WIDTH_DEFAULT" defaulting that the production
 * code did before refactor.
 */
START_TEST(test_target_flex_files_unset_zero_width_defaults)
{
	struct reffs_coding_spec unset = { 0, 0, 0 };

	uint32_t target = default_coding_resolve_target(
		&unset, LAYOUT4_FLEX_FILES_V2, 20, 0);

	/* REFFS_LAYOUT_WIDTH_DEFAULT is defined in reffs/server.h
	 * (which we don't include here) -- assert it's non-zero
	 * and not 20 (the spurious nds value). */
	ck_assert_uint_gt(target, 0);
	ck_assert_uint_ne(target, 20);
}
END_TEST

/* ------------------------------------------------------------------ */
/* default_coding_resolve_segment                                      */
/* ------------------------------------------------------------------ */

/*
 * Explicit RS(4,2), runway popped
 * 6 files (k + m == 6 == target).  ls_k must be 4 from the
 * config, NOT 6 from nfiles.  Deriving ls_k from nfiles would
 * corrupt the encoding geometry.
 */
START_TEST(test_segment_runway_target_drives_k_m)
{
	struct reffs_coding_spec rs = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 4,
		.cs_m = 2,
	};
	uint16_t k = 0, m = 0;
	uint32_t encoding = 0;

	int rc = default_coding_resolve_segment(&rs, 6, &k, &m, &encoding);

	ck_assert_int_eq(rc, 0);
	ck_assert_uint_eq(k, 4);
	ck_assert_uint_eq(m, 2);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_RS_VANDERMONDE);
}
END_TEST

/*
 * Mojette-sys(8,2), runway popped 10 files.  ls_k=8, ls_m=2,
 * encoding=MOJETTE_SYSTEMATIC.  Pins the encoding-type plumbing for
 * a non-RS spec.
 */
START_TEST(test_segment_mojette_sys_8_2_default)
{
	struct reffs_coding_spec moj = {
		.cs_encoding_type = REFFS_ENCODING_MOJETTE_SYSTEMATIC,
		.cs_k = 8,
		.cs_m = 2,
	};
	uint16_t k = 0, m = 0;
	uint32_t encoding = 0;

	int rc = default_coding_resolve_segment(&moj, 10, &k, &m, &encoding);

	ck_assert_int_eq(rc, 0);
	ck_assert_uint_eq(k, 8);
	ck_assert_uint_eq(m, 2);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_MOJETTE_SYSTEMATIC);
}
END_TEST

/*
 * default_coding wants k+m=6 but the runway popped only 5.
 * Resolve returns -EAGAIN, which the LAYOUTGET dispatch maps
 * to NFS4ERR_LAYOUTUNAVAILABLE.  Accepting ls_k=5, ls_m=0 would
 * silently degrade the configured geometry; this test catches
 * that regression.
 */
START_TEST(test_segment_insufficient_dstores)
{
	struct reffs_coding_spec rs = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 4,
		.cs_m = 2,
	};
	uint16_t k = 99, m = 99;
	uint32_t encoding = 99;

	int rc = default_coding_resolve_segment(&rs, 5, &k, &m, &encoding);

	ck_assert_int_eq(rc, -EAGAIN);
	/* Out params untouched on EAGAIN -- caller must not consume them. */
	ck_assert_uint_eq(k, 99);
	ck_assert_uint_eq(m, 99);
	ck_assert_uint_eq(encoding, 99);
}
END_TEST

/*
 * test_layoutget_dstore_count_drops: default_coding set
 * successfully when dstores were plentiful, but at LAYOUTGET
 * time one dstore is offline so the runway-pop short-falls.
 * Same -EAGAIN expectation as the insufficient_dstores case;
 * the distinct test name documents the operational scenario.
 */
START_TEST(test_segment_dstore_count_drops_returns_eagain)
{
	struct reffs_coding_spec rs = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 8,
		.cs_m = 2,
	};
	uint16_t k = 0, m = 0;
	uint32_t encoding = 0;

	/* k+m = 10, but runway only delivered 8 (two dstores down). */
	int rc = default_coding_resolve_segment(&rs, 8, &k, &m, &encoding);

	ck_assert_int_eq(rc, -EAGAIN);
}
END_TEST

/*
 * Unset default_coding: legacy behaviour preserved -- ls_k =
 * nfiles, ls_m = 0, encoding = PASSTHROUGH.  This is the path
 * exports without per-export configuration still take.
 */
START_TEST(test_segment_unset_falls_back_to_legacy)
{
	struct reffs_coding_spec unset = { 0, 0, 0 };
	uint16_t k = 0, m = 99;
	uint32_t encoding = 99;

	int rc = default_coding_resolve_segment(&unset, 6, &k, &m, &encoding);

	ck_assert_int_eq(rc, 0);
	ck_assert_uint_eq(k, 6);
	ck_assert_uint_eq(m, 0);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_PASSTHROUGH);
}
END_TEST

/*
 * Explicit PASSTHROUGH spec (k=anything, m=0) -- distinct from
 * the unset case in intent (admin explicitly chose
 * "passthrough" via TOML so cs_encoding_type is non-zero).  The
 * spec is therefore NOT formally "unset", but
 * default_coding_resolve_segment must observe the same legacy
 * behaviour: the runway count drives ls_k, ls_m = 0,
 * encoding = PASSTHROUGH.  The helper keys off cs_m == 0, which
 * PASSTHROUGH shares with REPLICATED -- REPLICATED is picked off
 * by encoding type before this fallthrough, so the explicit and
 * unset PASSTHROUGH paths still converge cleanly.
 */
START_TEST(test_segment_explicit_passthrough_equals_unset)
{
	struct reffs_coding_spec pt = {
		.cs_encoding_type = REFFS_ENCODING_PASSTHROUGH,
		.cs_k = 0,
		.cs_m = 0,
	};
	uint16_t k = 0, m = 0;
	uint32_t encoding = 0;

	/* Explicit PASSTHROUGH carries a non-zero encoding_type, so it
	 * is NOT the all-zero "unset" sentinel even though m == 0. */
	ck_assert(!reffs_coding_spec_is_unset(&pt));

	int rc = default_coding_resolve_segment(&pt, 4, &k, &m, &encoding);

	ck_assert_int_eq(rc, 0);
	ck_assert_uint_eq(k, 4);
	ck_assert_uint_eq(m, 0);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_PASSTHROUGH);
}
END_TEST

/*
 * REPLICATED is K copies and no parity, so cs_m is 0 and the
 * "m > 0" branch cannot see it.  Before it was picked off
 * separately, a declared "mirrored:K+0" fell through to the legacy
 * path and came back out as PASSTHROUGH -- the export said
 * replicated and the layout said plain.
 */
START_TEST(test_segment_replicated_honoured)
{
	struct reffs_coding_spec rep = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 3,
		.cs_m = 0,
	};
	uint16_t k = 0, m = 99;
	uint32_t encoding = 99;

	int rc = default_coding_resolve_segment(&rep, 3, &k, &m, &encoding);

	ck_assert_int_eq(rc, 0);
	ck_assert_uint_eq(k, 3);
	ck_assert_uint_eq(m, 0);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_REPLICATED);
}
END_TEST

START_TEST(test_segment_single_copy_stays_replicated)
{
	struct reffs_coding_spec rep = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 1,
		.cs_m = 0,
	};
	uint16_t k = 0, m = 99;
	uint32_t encoding = 99;

	ck_assert_int_eq(
		default_coding_resolve_segment(&rep, 1, &k, &m, &encoding), 0);
	ck_assert_uint_eq(k, 1);
	ck_assert_uint_eq(m, 0);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_REPLICATED);
}
END_TEST

/*
 * The declared replica count wins over the runway count.  A surplus
 * runway must not silently widen the layout -- the same bug the
 * m > 0 path was fixed for.
 */
START_TEST(test_segment_replicated_ignores_surplus_runway)
{
	struct reffs_coding_spec rep = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 3,
		.cs_m = 0,
	};
	uint16_t k = 0, m = 99;
	uint32_t encoding = 99;

	int rc = default_coding_resolve_segment(&rep, 8, &k, &m, &encoding);

	ck_assert_int_eq(rc, 0);
	ck_assert_uint_eq(k, 3);
	ck_assert_uint_eq(encoding, FFV2_ENCODING_REPLICATED);
}
END_TEST

/* Too few runway files for the declared replica count. */
START_TEST(test_segment_replicated_short_runway_eagain)
{
	struct reffs_coding_spec rep = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 4,
		.cs_m = 0,
	};
	uint16_t k = 0, m = 0;
	uint32_t encoding = 0;

	int rc = default_coding_resolve_segment(&rep, 3, &k, &m, &encoding);

	ck_assert_int_eq(rc, -EAGAIN);
}
END_TEST

static void check_v2_wire_shape(uint32_t encoding, uint32_t nfiles, uint16_t k,
				uint16_t m, uint32_t stripe_unit)
{
	struct layout_data_file files[3] = { 0 };
	struct layout_segment seg = {
		.ls_k = k,
		.ls_m = m,
		.ls_stripe_unit = stripe_unit,
		.ls_nfiles = nfiles,
		.ls_files = files,
		.ls_checksum_algorithm = CHECKSUM_ALG_CRC32,
	};
	ffv2_layout4 decoded = { 0 };
	u_long body_size = 0;
	char *body = NULL;
	XDR xdrs;

	for (uint32_t i = 0; i < nfiles; i++) {
		files[i].ldf_dstore_id = 100 + i;
		files[i].ldf_fh_len = 1;
		files[i].ldf_fh[0] = (uint8_t)(0x40 + i);
		files[i].ldf_uid = 1000 + i;
		files[i].ldf_gid = 2000 + i;
	}
	ck_assert_int_eq(layoutget_build_v2(&seg, encoding, 77, NULL, &body,
					    &body_size),
			 NFS4_OK);
	ck_assert_ptr_nonnull(body);
	xdrmem_create(&xdrs, body, body_size, XDR_DECODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &decoded));
	xdr_destroy(&xdrs);

	bool passthrough = encoding == FFV2_ENCODING_PASSTHROUGH;
	bool replicated = encoding == FFV2_ENCODING_REPLICATED;
	bool separate_copies = passthrough || replicated;
	uint32_t expected_mirrors = passthrough ? nfiles : replicated ? k : 1;

	ck_assert_uint_eq(decoded.ffv2l_flags & FFV2_FLAGS_NO_IO_THRU_MDS,
			  FFV2_FLAGS_NO_IO_THRU_MDS);
	ck_assert_uint_eq(decoded.ffv2l_mirrors.ffv2l_mirrors_len,
			  expected_mirrors);
	for (uint32_t mi = 0; mi < expected_mirrors; mi++) {
		ffv2_mirror4 *mirror =
			&decoded.ffv2l_mirrors.ffv2l_mirrors_val[mi];
		ffv2_data_protection4 *protection =
			&mirror->ffv2m_encoding_type_data
				 .ffv2_encoding_type_data4_u.ffv2etd_protection;
		ffv2_stripes4 *stripe;
		uint32_t expected_servers = separate_copies ? 1 : nfiles;

		ck_assert_uint_eq(
			mirror->ffv2m_encoding_type_data.ffv2etd_encoding,
			encoding);
		ck_assert_uint_eq(mirror->ffv2m_client_id, 77);
		ck_assert_uint_eq(mirror->ffv2m_checksum_algorithm,
				  CHECKSUM_ALG_CRC32);
		ck_assert_uint_eq(mirror->ffv2m_striping_unit_size,
				  stripe_unit ? stripe_unit : 4096);
		ck_assert_uint_eq(protection->ffv2dp_data, passthrough ? 1 : k);
		ck_assert_uint_eq(protection->ffv2dp_parity,
				  passthrough ? nfiles - 1 : m);
		ck_assert_uint_eq(mirror->ffv2m_stripes.ffv2m_stripes_len, 1);
		stripe = &mirror->ffv2m_stripes.ffv2m_stripes_val[0];
		ck_assert_uint_eq(
			stripe->ffv2s_data_servers.ffv2s_data_servers_len,
			expected_servers);
		for (uint32_t di = 0; di < expected_servers; di++) {
			uint32_t file = separate_copies ? mi : di;
			uint32_t device_id;
			ffv2_data_server4 *ds =
				&stripe->ffv2s_data_servers
					 .ffv2s_data_servers_val[di];
			ffv2_file_info4 *fi =
				&ds->ffv2ds_file_info.ffv2ds_file_info_val[0];

			ck_assert_uint_eq(
				ds->ffv2ds_file_info.ffv2ds_file_info_len, 1);
			memcpy(&device_id, ds->ffv2ds_deviceid + 12,
			       sizeof(device_id));
			ck_assert_uint_eq(ntohl(device_id), 100 + file);
			ck_assert_uint_eq(fi->ffv2fi_fh_vers.nfs_fh4_len, 1);
			ck_assert_uint_eq(
				(uint8_t)fi->ffv2fi_fh_vers.nfs_fh4_val[0],
				0x40 + file);
			ck_assert_uint_eq(ds->ffv2ds_flags &
						  FFV2_DS_FLAGS_ACTIVE,
					  (passthrough || file < k) ?
						  FFV2_DS_FLAGS_ACTIVE :
						  0);
		}
	}
	/* Optional, exact producer bytes for an offline peer-decoder fixture.
	 * The caller supplies a new task-owned directory; exclusive creation
	 * prevents a repeated run from replacing prior evidence.
	 */
	const char *export_dir = getenv("REFFS_FFV2_WIRE_EXPORT_DIR");
	const char *export_name = NULL;

	if (encoding == FFV2_ENCODING_PASSTHROUGH && nfiles == 1 && k == 1 &&
	    m == 0 && stripe_unit == 65536)
		export_name = "passthrough-one.ffv2";
	else if (encoding == FFV2_ENCODING_PASSTHROUGH && nfiles == 3 &&
		 k == 3 && m == 0 && stripe_unit == 65536)
		export_name = "passthrough-three.ffv2";
	else if (encoding == FFV2_ENCODING_RS_VANDERMONDE && nfiles == 3 &&
		 k == 2 && m == 1 && stripe_unit == 65536)
		export_name = "rs-two-plus-one.ffv2";
	else if (encoding == FFV2_ENCODING_REPLICATED && nfiles == 2 &&
		 k == 2 && m == 0 && stripe_unit == 65536)
		export_name = "replicated-two.ffv2";
	if (export_dir && export_name) {
		char path[512];
		int n = snprintf(path, sizeof(path), "%s/%s", export_dir,
				 export_name);
		ck_assert_int_ge(n, 0);
		ck_assert_int_lt(n, (int)sizeof(path));
		FILE *fp = fopen(path, "wbx");
		ck_assert_ptr_nonnull(fp);
		ck_assert(fwrite(body, 1, body_size, fp) == body_size);
		ck_assert_int_eq(fclose(fp), 0);
	}
	xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&decoded);
	free(body);
}

START_TEST(test_passthrough_one_copy_wire_shape)
{
	check_v2_wire_shape(FFV2_ENCODING_PASSTHROUGH, 1, 1, 0, 65536);
}
END_TEST

START_TEST(test_passthrough_three_copy_wire_shape)
{
	check_v2_wire_shape(FFV2_ENCODING_PASSTHROUGH, 3, 3, 0, 65536);
}
END_TEST

START_TEST(test_rs_wire_shape_preserved)
{
	check_v2_wire_shape(FFV2_ENCODING_RS_VANDERMONDE, 3, 2, 1, 65536);
}
END_TEST

START_TEST(test_replicated_two_copy_wire_shape)
{
	check_v2_wire_shape(FFV2_ENCODING_REPLICATED, 2, 2, 0, 65536);
}
END_TEST

START_TEST(test_replicated_single_copy_wire_shape)
{
	check_v2_wire_shape(FFV2_ENCODING_REPLICATED, 1, 1, 0, 65536);
}
END_TEST

START_TEST(test_replicated_surplus_runway_excluded)
{
	check_v2_wire_shape(FFV2_ENCODING_REPLICATED, 3, 2, 0, 65536);
}
END_TEST

START_TEST(test_chunked_zero_unit_legacy_fallback)
{
	check_v2_wire_shape(FFV2_ENCODING_REPLICATED, 2, 2, 0, 0);
}
END_TEST

START_TEST(test_chunked_max_unit_wire_shape)
{
	check_v2_wire_shape(FFV2_ENCODING_REPLICATED, 2, 2, 0,
			    CHUNK_MAX_PAYLOAD_BYTES);
}
END_TEST

static void check_v2_maximum_separate_copy_body(uint32_t encoding)
{
	struct layout_data_file files[LAYOUT_SEG_MAX_FILES] = { 0 };
	struct layout_segment seg = {
		.ls_k = LAYOUT_SEG_MAX_FILES,
		.ls_m = 0,
		.ls_stripe_unit = 65536,
		.ls_nfiles = LAYOUT_SEG_MAX_FILES,
		.ls_files = files,
		.ls_checksum_algorithm = CHECKSUM_ALG_CRC32,
	};
	ffv2_layout4 decoded = { 0 };
	u_long body_size = 0;
	char *body = NULL;
	XDR xdrs;

	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		files[i].ldf_dstore_id = 100 + i;
		files[i].ldf_fh_len = LAYOUT_SEG_MAX_FH;
		memset(files[i].ldf_fh, (uint8_t)i, sizeof(files[i].ldf_fh));
		files[i].ldf_uid = UINT32_MAX;
		files[i].ldf_gid = UINT32_MAX;
	}
	ck_assert_int_eq(layoutget_build_v2(&seg, encoding, 77, NULL, &body,
					    &body_size),
			 NFS4_OK);
	ck_assert_ptr_nonnull(body);
	ck_assert_uint_eq(body_size, 7820);
	ck_assert_uint_le(body_size, REFFS_V4_ISSUED_LAYOUT_MAX_BODY);
	xdrmem_create(&xdrs, body, body_size, XDR_DECODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &decoded));
	xdr_destroy(&xdrs);
	ck_assert_uint_eq(decoded.ffv2l_mirrors.ffv2l_mirrors_len,
			  LAYOUT_SEG_MAX_FILES);
	for (uint32_t i = 0; i < LAYOUT_SEG_MAX_FILES; i++) {
		ffv2_mirror4 *mirror =
			&decoded.ffv2l_mirrors.ffv2l_mirrors_val[i];
		ffv2_stripes4 *stripe;
		ffv2_data_server4 *ds;
		ffv2_file_info4 *fi;

		ck_assert_uint_eq(mirror->ffv2m_stripes.ffv2m_stripes_len, 1);
		stripe = mirror->ffv2m_stripes.ffv2m_stripes_val;
		ck_assert_uint_eq(
			stripe->ffv2s_data_servers.ffv2s_data_servers_len, 1);
		ds = stripe->ffv2s_data_servers.ffv2s_data_servers_val;
		ck_assert_uint_eq(ds->ffv2ds_file_info.ffv2ds_file_info_len, 1);
		fi = ds->ffv2ds_file_info.ffv2ds_file_info_val;
		ck_assert_uint_eq(fi->ffv2fi_fh_vers.nfs_fh4_len,
				  LAYOUT_SEG_MAX_FH);
		ck_assert_uint_eq(ds->ffv2ds_user.utf8string_len, 10);
		ck_assert_uint_eq(ds->ffv2ds_group.utf8string_len, 10);
	}
	xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&decoded);
	free(body);
}

START_TEST(test_passthrough_maximum_issued_body)
{
	check_v2_maximum_separate_copy_body(FFV2_ENCODING_PASSTHROUGH);
}
END_TEST

START_TEST(test_replicated_maximum_issued_body)
{
	check_v2_maximum_separate_copy_body(FFV2_ENCODING_REPLICATED);
}
END_TEST

START_TEST(test_chunked_unit_range_refusal)
{
	struct layout_data_file file = { .ldf_dstore_id = 100 };
	struct layout_segment seg = {
		.ls_k = 1,
		.ls_nfiles = 1,
		.ls_files = &file,
	};
	char *body = NULL;
	u_long size = 0;

	seg.ls_stripe_unit = 63;
	ck_assert_int_eq(layoutget_build_v2(&seg, FFV2_ENCODING_REPLICATED, 77,
					    NULL, &body, &size),
			 NFS4ERR_LAYOUTUNAVAILABLE);
	seg.ls_stripe_unit = CHUNK_MAX_PAYLOAD_BYTES + 1;
	ck_assert_int_eq(layoutget_build_v2(&seg, FFV2_ENCODING_REPLICATED, 77,
					    NULL, &body, &size),
			 NFS4ERR_LAYOUTUNAVAILABLE);
	ck_assert_ptr_null(body);
	ck_assert_uint_eq(size, 0);
}
END_TEST

START_TEST(test_new_layout_unit_preflight)
{
	struct reffs_coding_spec unset = { 0 };
	struct reffs_coding_spec replicated = {
		.cs_encoding_type = REFFS_ENCODING_REPLICATED,
		.cs_k = 2,
	};
	struct reffs_coding_spec passthrough = {
		.cs_encoding_type = REFFS_ENCODING_PASSTHROUGH,
		.cs_k = 1,
	};
	struct reffs_coding_spec rs = {
		.cs_encoding_type = REFFS_ENCODING_RS_VANDERMONDE,
		.cs_k = 2,
		.cs_m = 1,
	};

	ck_assert(ffv2_new_layout_stripe_unit_valid(LAYOUT4_FLEX_FILES_V2, 0,
						    &replicated));
	ck_assert(ffv2_new_layout_stripe_unit_valid(LAYOUT4_FLEX_FILES_V2, 64,
						    &replicated));
	ck_assert(ffv2_new_layout_stripe_unit_valid(
		LAYOUT4_FLEX_FILES_V2, CHUNK_MAX_PAYLOAD_BYTES, &replicated));
	ck_assert(!ffv2_new_layout_stripe_unit_valid(LAYOUT4_FLEX_FILES_V2, 63,
						     &replicated));
	ck_assert(!ffv2_new_layout_stripe_unit_valid(
		LAYOUT4_FLEX_FILES_V2, CHUNK_MAX_PAYLOAD_BYTES + 1,
		&replicated));
	ck_assert(!ffv2_new_layout_stripe_unit_valid(
		LAYOUT4_FLEX_FILES_V2, CHUNK_MAX_PAYLOAD_BYTES + 1, &rs));
	ck_assert(ffv2_new_layout_stripe_unit_valid(LAYOUT4_FLEX_FILES_V2,
						    CHUNK_MAX_PAYLOAD_BYTES + 1,
						    &passthrough));
	ck_assert(ffv2_new_layout_stripe_unit_valid(
		LAYOUT4_FLEX_FILES_V2, CHUNK_MAX_PAYLOAD_BYTES + 1, &unset));
	ck_assert(ffv2_new_layout_stripe_unit_valid(LAYOUT4_FLEX_FILES, 63,
						    &replicated));
}
END_TEST

/* ------------------------------------------------------------------ */

static Suite *default_coding_dispatch_suite(void)
{
	Suite *s = suite_create("default_coding_dispatch");

	TCase *tc_target = tcase_create("resolve_target");
	tcase_add_test(tc_target, test_target_file_layout_returns_nds);
	tcase_add_test(tc_target, test_target_flex_files_uses_k_plus_m);
	tcase_add_test(tc_target,
		       test_target_flex_files_unset_uses_layout_width);
	tcase_add_test(tc_target,
		       test_target_flex_files_unset_zero_width_defaults);
	suite_add_tcase(s, tc_target);

	TCase *tc_seg = tcase_create("resolve_segment");
	tcase_add_test(tc_seg, test_segment_runway_target_drives_k_m);
	tcase_add_test(tc_seg, test_segment_mojette_sys_8_2_default);
	tcase_add_test(tc_seg, test_segment_insufficient_dstores);
	tcase_add_test(tc_seg, test_segment_dstore_count_drops_returns_eagain);
	tcase_add_test(tc_seg, test_segment_unset_falls_back_to_legacy);
	tcase_add_test(tc_seg, test_segment_explicit_passthrough_equals_unset);
	tcase_add_test(tc_seg, test_segment_replicated_honoured);
	tcase_add_test(tc_seg, test_segment_single_copy_stays_replicated);
	tcase_add_test(tc_seg, test_segment_replicated_ignores_surplus_runway);
	tcase_add_test(tc_seg, test_segment_replicated_short_runway_eagain);
	tcase_add_test(tc_seg, test_passthrough_one_copy_wire_shape);
	tcase_add_test(tc_seg, test_passthrough_three_copy_wire_shape);
	tcase_add_test(tc_seg, test_replicated_two_copy_wire_shape);
	tcase_add_test(tc_seg, test_replicated_single_copy_wire_shape);
	tcase_add_test(tc_seg, test_replicated_surplus_runway_excluded);
	tcase_add_test(tc_seg, test_rs_wire_shape_preserved);
	tcase_add_test(tc_seg, test_chunked_zero_unit_legacy_fallback);
	tcase_add_test(tc_seg, test_chunked_max_unit_wire_shape);
	tcase_add_test(tc_seg, test_passthrough_maximum_issued_body);
	tcase_add_test(tc_seg, test_replicated_maximum_issued_body);
	tcase_add_test(tc_seg, test_chunked_unit_range_refusal);
	tcase_add_test(tc_seg, test_new_layout_unit_preflight);
	suite_add_tcase(s, tc_seg);

	return s;
}

int main(void)
{
	return reffs_test_run_suite(default_coding_dispatch_suite(), NULL,
				    NULL);
}
