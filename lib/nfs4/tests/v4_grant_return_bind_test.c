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

#include "nfsv42_xdr.h"
#include "nfs4/v4_grant_return_bind.h"

struct fixture {
	uint8_t issued_body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint8_t raw_body[4096];
	uint8_t seals[32 * 32];
	size_t raw_length;
	struct reffs_v4_issued_layout grant;
	struct reffs_v4_ioerr_batch batch;
	struct reffs_v4_ioerr_receipt receipts[32];
	ffv2_ioerr4 ioerrs[32];
	device_error4 device_errors[32];
};

static void encode_return(struct fixture *f, unsigned int count)
{
	ffv2_layoutreturn4 returned = { 0 };
	uint8_t encoded[REFFS_V4_IOERR_RECEIPT_LEN];
	XDR xdr;

	returned.ffv2lr_ioerr_report.ffv2lr_ioerr_report_len = count;
	returned.ffv2lr_ioerr_report.ffv2lr_ioerr_report_val = f->ioerrs;
	xdrmem_create(&xdr, (char *)f->raw_body, sizeof(f->raw_body),
		      XDR_ENCODE);
	ck_assert(xdr_ffv2_layoutreturn4(&xdr, &returned));
	f->raw_length = xdr_getpos(&xdr);
	xdr_destroy(&xdr);
	ck_assert_ptr_nonnull(
		SHA256(f->raw_body, f->raw_length, f->batch.raw_body_digest));
	for (unsigned int i = 0; i < count; i++) {
		ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(&f->receipts[i],
							       encoded,
							       sizeof(encoded)),
				 0);
		memcpy(f->seals + i * 32, encoded + 128, 32);
	}
}

static void fixture_init_coding(struct fixture *f, unsigned int count,
				ffv2_encoding_type4 coding)
{
	ffv2_layout4 layout = { 0 };
	ffv2_mirror4 mirrors[32] = { 0 };
	ffv2_stripes4 stripes[32] = { 0 };
	ffv2_data_server4 servers[32] = { 0 };
	ffv2_file_info4 infos[32] = { 0 };
	char handles[32] = { 0 };
	XDR xdr;

	ck_assert(count >= 1 && count <= 32);
	ck_assert(coding == FFV2_ENCODING_PASSTHROUGH ||
		  coding == FFV2_ENCODING_REPLICATED);
	memset(f, 0, sizeof(*f));
	memset(f->grant.store_id, 1, 16);
	memset(f->grant.super_id, 2, 16);
	memset(f->grant.file_id, 3, 16);
	memset(f->grant.stateid, 4, 16);
	memset(f->grant.client_verifier, 5, 8);
	f->grant.inode_no = 7;
	f->grant.grant_serial = 8;
	f->grant.clientid = 9;
	f->grant.offset = 0;
	f->grant.length = 8192;
	f->grant.iomode = LAYOUTIOMODE4_READ;
	f->grant.encoding = coding;

	layout.ffv2l_mirrors.ffv2l_mirrors_len = count;
	layout.ffv2l_mirrors.ffv2l_mirrors_val = mirrors;
	for (unsigned int i = 0; i < count; i++) {
		ffv2_mirror4 *mirror = &mirrors[i];
		ffv2_data_server4 *server = &servers[i];
		ffv2_file_info4 *info = &infos[i];
		struct reffs_v4_ioerr_receipt *receipt = &f->receipts[i];

		mirror->ffv2m_encoding_type_data.ffv2etd_encoding = coding;
		if (coding == FFV2_ENCODING_REPLICATED) {
			mirror->ffv2m_encoding_type_data
				.ffv2_encoding_type_data4_u
				.ffv2etd_replicated_protection.ffv2dp_data =
				count;
		} else {
			mirror->ffv2m_encoding_type_data
				.ffv2_encoding_type_data4_u
				.ffv2etd_passthrough_protection.ffv2dp_data = 1;
			mirror->ffv2m_encoding_type_data
				.ffv2_encoding_type_data4_u
				.ffv2etd_passthrough_protection.ffv2dp_parity =
				count - 1;
		}
		mirror->ffv2m_striping = FFV2_STRIPING_DENSE;
		mirror->ffv2m_striping_unit_size = 4096;
		mirror->ffv2m_client_id = 1;
		mirror->ffv2m_checksum_algorithm = CHECKSUM_ALG_CRC32;
		mirror->ffv2m_stripes.ffv2m_stripes_len = 1;
		mirror->ffv2m_stripes.ffv2m_stripes_val = &stripes[i];
		stripes[i].ffv2s_data_servers.ffv2s_data_servers_len = 1;
		stripes[i].ffv2s_data_servers.ffv2s_data_servers_val = server;
		memset(server->ffv2ds_deviceid, 0x20 + i, 16);
		server->ffv2ds_efficiency = 1;
		server->ffv2ds_file_info.ffv2ds_file_info_len = 1;
		server->ffv2ds_file_info.ffv2ds_file_info_val = info;
		server->ffv2ds_flags = FFV2_DS_FLAGS_ACTIVE;
		if (coding == FFV2_ENCODING_REPLICATED)
			memset(info->ffv2fi_stateid.other, 0x30 + i,
			       sizeof(info->ffv2fi_stateid.other));
		handles[i] = (char)(i + 1);
		info->ffv2fi_fh_vers.nfs_fh4_len = 1;
		info->ffv2fi_fh_vers.nfs_fh4_val = &handles[i];

		memcpy(receipt->store_id, f->grant.store_id, 16);
		memcpy(receipt->super_id, f->grant.super_id, 16);
		memcpy(receipt->file_id, f->grant.file_id, 16);
		receipt->inode_no = f->grant.inode_no;
		memcpy(receipt->stateid + 4, info->ffv2fi_stateid.other, 12);
		memcpy(receipt->deviceid, server->ffv2ds_deviceid, 16);
		receipt->offset = 100;
		receipt->length = 20;
		receipt->status = NFS4ERR_IO;
		receipt->opnum = OP_READ;

		f->ioerrs[i].ffv2ie_offset = receipt->offset;
		f->ioerrs[i].ffv2ie_length = receipt->length;
		f->ioerrs[i].ffv2ie_stateid = info->ffv2fi_stateid;
		f->ioerrs[i].ffv2ie_errors.ffv2ie_errors_len = 1;
		f->ioerrs[i].ffv2ie_errors.ffv2ie_errors_val =
			&f->device_errors[i];
		memcpy(f->device_errors[i].de_deviceid, server->ffv2ds_deviceid,
		       16);
		f->device_errors[i].de_status = NFS4ERR_IO;
		f->device_errors[i].de_opnum = OP_READ;
	}
	xdrmem_create(&xdr, (char *)f->issued_body, sizeof(f->issued_body),
		      XDR_ENCODE);
	ck_assert(xdr_ffv2_layout4(&xdr, &layout));
	f->grant.body_len = xdr_getpos(&xdr);
	xdr_destroy(&xdr);
	f->grant.body = f->issued_body;

	memcpy(f->batch.store_id, f->grant.store_id, 16);
	memcpy(f->batch.super_id, f->grant.super_id, 16);
	memcpy(f->batch.file_id, f->grant.file_id, 16);
	memcpy(f->batch.stateid, f->grant.stateid, 16);
	memcpy(f->batch.client_verifier, f->grant.client_verifier, 8);
	f->batch.inode_no = f->grant.inode_no;
	f->batch.grant_serial = f->grant.grant_serial;
	f->batch.clientid = f->grant.clientid;
	f->batch.layout_type = LAYOUT4_FLEX_FILES_V2;
	f->batch.iomode = LAYOUTIOMODE4_READ;
	f->batch.offset = 0;
	f->batch.length = 4096;
	f->batch.receipt_count = count;
	f->batch.receipt_seals = f->seals;
	encode_return(f, count);
}

static void fixture_init(struct fixture *f, unsigned int count)
{
	fixture_init_coding(f, count, FFV2_ENCODING_REPLICATED);
}

static int bind_fixture(const struct fixture *f, unsigned int count)
{
	return reffs_v4_grant_return_bind(&f->grant, &f->batch, f->raw_body,
					  f->raw_length, f->receipts, count,
					  count * 32);
}

START_TEST(test_exact_one_and_two_member_returns)
{
	struct fixture f;

	fixture_init(&f, 1);
	ck_assert_int_eq(bind_fixture(&f, 1), 0);
	f.batch.iomode = LAYOUTIOMODE4_ANY;
	ck_assert_int_eq(bind_fixture(&f, 1), 0);
	fixture_init(&f, 2);
	ck_assert_int_eq(bind_fixture(&f, 2), 0);
	fixture_init(&f, 32);
	ck_assert_int_eq(bind_fixture(&f, 32), 0);
	fixture_init_coding(&f, 2, FFV2_ENCODING_PASSTHROUGH);
	ck_assert_int_eq(bind_fixture(&f, 2), 0);
}
END_TEST

START_TEST(test_cold_codec_records_bind)
{
	struct fixture f;
	struct reffs_v4_issued_layout grant = { 0 };
	struct reffs_v4_ioerr_batch batch = { 0 };
	struct reffs_v4_ioerr_receipt receipts[2] = { 0 };
	uint8_t grant_bytes[REFFS_V4_ISSUED_LAYOUT_MAX_LEN];
	uint8_t grant_body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint8_t batch_bytes[REFFS_V4_IOERR_BATCH_FIXED_LEN + 64];
	uint8_t seals[64], receipt_bytes[REFFS_V4_IOERR_RECEIPT_LEN];
	size_t written;

	fixture_init(&f, 2);
	ck_assert_int_eq(reffs_v4_issued_layout_encode(&f.grant, grant_bytes,
						       sizeof(grant_bytes),
						       &written),
			 0);
	ck_assert_int_eq(reffs_v4_issued_layout_decode(grant_bytes, written,
						       &grant, grant_body,
						       sizeof(grant_body)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_encode(&f.batch, batch_bytes,
						     sizeof(batch_bytes),
						     &written),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_decode(batch_bytes, written,
						     &batch, seals, 2),
			 0);
	for (unsigned int i = 0; i < 2; i++) {
		ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(
					 &f.receipts[i], receipt_bytes,
					 sizeof(receipt_bytes)),
				 0);
		ck_assert_int_eq(reffs_v4_ioerr_receipt_decode(
					 receipt_bytes, sizeof(receipt_bytes),
					 &receipts[i]),
				 0);
	}
	ck_assert_int_eq(reffs_v4_grant_return_bind(&grant, &batch, f.raw_body,
						    f.raw_length, receipts, 2,
						    sizeof(seals)),
			 0);
}
END_TEST

START_TEST(test_identity_and_range_refusals)
{
	struct fixture f;

	fixture_init(&f, 1);
	f.batch.clientid++;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.clientid--;
	f.batch.stateid[0] ^= 1;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.stateid[0] ^= 1;
	f.batch.grant_serial++;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.grant_serial--;
	f.batch.file_id[0] ^= 1;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.file_id[0] ^= 1;
	f.batch.offset = 8192;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.offset = 0;
	f.batch.length = 10;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.length = 4096;
	f.batch.iomode = LAYOUTIOMODE4_RW;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.batch.iomode = LAYOUTIOMODE4_READ;
	f.grant.encoding = FFV2_ENCODING_XOR_PARITY;
	ck_assert_int_eq(bind_fixture(&f, 1), -EOPNOTSUPP);
}
END_TEST

START_TEST(test_wrong_member_and_receipt_refusals)
{
	struct fixture f;

	fixture_init(&f, 2);
	f.device_errors[1].de_deviceid[0] ^= 1;
	f.receipts[1].deviceid[0] ^= 1;
	encode_return(&f, 2);
	ck_assert_int_eq(bind_fixture(&f, 2), -EBADMSG);
	fixture_init(&f, 1);
	f.ioerrs[0].ffv2ie_stateid.other[0] ^= 1;
	f.receipts[0].stateid[4] ^= 1;
	encode_return(&f, 1);
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	fixture_init(&f, 1);
	f.seals[0] ^= 1;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	fixture_init(&f, 1);
	ck_assert_int_eq(reffs_v4_grant_return_bind(&f.grant, &f.batch,
						    f.raw_body, f.raw_length,
						    f.receipts, 1, 31),
			 -EINVAL);
}
END_TEST

START_TEST(test_malformed_and_trailing_bodies_refuse)
{
	struct fixture f;
	uint8_t prior_raw[sizeof(f.raw_body)];

	fixture_init(&f, 1);
	memcpy(prior_raw, f.raw_body, sizeof(prior_raw));
	f.grant.body_len++;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.grant.body_len--;
	f.issued_body[3] =
		33; /* more mirrors than the retained issuer allows */
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	f.issued_body[3] = 1;
	f.raw_body[f.raw_length++] = 0;
	ck_assert_ptr_nonnull(
		SHA256(f.raw_body, f.raw_length, f.batch.raw_body_digest));
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
	ck_assert_mem_eq(f.raw_body, prior_raw, f.raw_length - 1);
	f.raw_length--;
	f.ioerrs[0].ffv2ie_errors.ffv2ie_errors_len = 0;
	encode_return(&f, 1);
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
}
END_TEST

START_TEST(test_unsupported_stats_and_body_digest_refuse)
{
	struct fixture f;

	fixture_init(&f, 1);
	f.raw_body[f.raw_length - 1] = 1;
	ck_assert_ptr_nonnull(
		SHA256(f.raw_body, f.raw_length, f.batch.raw_body_digest));
	ck_assert_int_eq(bind_fixture(&f, 1), -EOPNOTSUPP);
	fixture_init(&f, 1);
	f.batch.raw_body_digest[0] ^= 1;
	ck_assert_int_eq(bind_fixture(&f, 1), -EBADMSG);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 grant/return binding");
	TCase *cases = tcase_create("offline join");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_exact_one_and_two_member_returns);
	tcase_add_test(cases, test_cold_codec_records_bind);
	tcase_add_test(cases, test_identity_and_range_refusals);
	tcase_add_test(cases, test_wrong_member_and_receipt_refusals);
	tcase_add_test(cases, test_malformed_and_trailing_bodies_refuse);
	tcase_add_test(cases, test_unsupported_stats_and_body_digest_refuse);
	suite_add_tcase(suite, cases);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
