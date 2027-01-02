/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <check.h>
#include <openssl/sha.h>

#include "nfsv42_xdr.h"
#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_grant_return_stage.h"
#include "nfs4/v4_ioerr_batch_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"
#include "nfs4/v4_issued_layout_io.h"
#include "nfs4/v4_return_outcome.h"

static char stage_directory[] = "/home/loghyr/obj/reffs-v4-grant-stage-XXXXXX";
static int stage_dirfd;
static bool fail_batch_directory_sync;
static bool fail_receipt_directory_sync;
static bool fail_outcome_directory_sync;

int reffs_v4_return_outcome_sync_directory(int dirfd)
{
	if (fail_outcome_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_ioerr_receipt_sync_directory(int dirfd)
{
	if (fail_receipt_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

int reffs_v4_ioerr_batch_sync_directory(int dirfd)
{
	if (fail_batch_directory_sync) {
		errno = EIO;
		return -1;
	}
	return fsync(dirfd);
}

static void stage_setup(void)
{
	memcpy(stage_directory, "/home/loghyr/obj/reffs-v4-grant-stage-XXXXXX",
	       sizeof(stage_directory));
	ck_assert_ptr_nonnull(mkdtemp(stage_directory));
	stage_dirfd = open(stage_directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	ck_assert_int_ge(stage_dirfd, 0);
	fail_batch_directory_sync = false;
	fail_receipt_directory_sync = false;
	fail_outcome_directory_sync = false;
}

static void stage_teardown(void)
{
	DIR *directory = fdopendir(dup(stage_dirfd));
	struct dirent *entry;

	ck_assert_ptr_nonnull(directory);
	while ((entry = readdir(directory))) {
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		ck_assert_int_eq(unlinkat(stage_dirfd, entry->d_name, 0), 0);
	}
	ck_assert_int_eq(closedir(directory), 0);
	ck_assert_int_eq(close(stage_dirfd), 0);
	ck_assert_int_eq(rmdir(stage_directory), 0);
}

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

START_TEST(test_linux_layoutreturn_literal_body)
{
	/* The leading opaque length is outside ffv2_layoutreturn4. */
	static const uint8_t wire[] = {
		0x00, 0x00, 0x00, 0x44, 0x00, 0x00, 0x00, 0x01, 0x01,
		0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x11, 0x12,
		0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x20, 0x21, 0x22,
		0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b,
		0x2c, 0x2d, 0x2e, 0x2f, 0x00, 0x00, 0x00, 0x01, 0x40,
		0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
		0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f, 0x00, 0x00, 0x00,
		0x05, 0x00, 0x00, 0x00, 0x53, 0x00, 0x00, 0x00, 0x00,
	};
	ffv2_layoutreturn4 returned = { 0 };
	struct reffs_v4_ioerr_batch batch = { 0 };
	struct reffs_v4_ioerr_receipt receipt = { 0 };
	uint8_t seal[32];
	uint8_t encoded[sizeof(wire) - 4] = { 0 };
	ffv2_ioerr4 *error;
	device_error4 *device;
	XDR xdr;

	ck_assert_int_eq(sizeof(wire), 72);
	xdrmem_create(&xdr, (char *)wire + 4, sizeof(wire) - 4, XDR_DECODE);
	ck_assert(xdr_ffv2_layoutreturn4(&xdr, &returned));
	ck_assert_int_eq(xdr_getpos(&xdr), sizeof(wire) - 4);
	xdr_destroy(&xdr);
	ck_assert_int_eq(returned.ffv2lr_ioerr_report.ffv2lr_ioerr_report_len,
			 1);
	ck_assert_int_eq(
		returned.ffv2lr_iostats_report.ffv2lr_iostats_report_len, 0);
	error = &returned.ffv2lr_ioerr_report.ffv2lr_ioerr_report_val[0];
	ck_assert(error->ffv2ie_offset == UINT64_C(0x0102030405060708));
	ck_assert(error->ffv2ie_length == UINT64_C(0x1112131415161718));
	ck_assert_int_eq(error->ffv2ie_stateid.seqid, 0x20212223);
	ck_assert_int_eq(memcmp(error->ffv2ie_stateid.other, wire + 28, 12), 0);
	ck_assert_int_eq(error->ffv2ie_errors.ffv2ie_errors_len, 1);
	device = &error->ffv2ie_errors.ffv2ie_errors_val[0];
	ck_assert_int_eq(memcmp(device->de_deviceid, wire + 44, 16), 0);
	ck_assert_int_eq(device->de_status, NFS4ERR_IO);
	ck_assert_int_eq(device->de_opnum, OP_CHUNK_READ);
	xdrmem_create(&xdr, (char *)encoded, sizeof(encoded), XDR_ENCODE);
	ck_assert(xdr_ffv2_layoutreturn4(&xdr, &returned));
	ck_assert_int_eq(xdr_getpos(&xdr), sizeof(encoded));
	xdr_destroy(&xdr);
	ck_assert_int_eq(memcmp(encoded, wire + 4, sizeof(encoded)), 0);
	memset(batch.store_id, 1, 16);
	memset(batch.super_id, 2, 16);
	memset(batch.file_id, 3, 16);
	batch.inode_no = 4;
	batch.length = UINT64_MAX;
	ck_assert_int_eq(reffs_v4_grant_return_collect(
				 wire + 4, sizeof(wire) - 4, &batch, &receipt,
				 1, seal, sizeof(seal)),
			 0);
	ck_assert_uint_eq(batch.receipt_count, 1);
	ck_assert_ptr_eq(batch.receipt_seals, seal);
	ck_assert(receipt.offset == UINT64_C(0x0102030405060708));
	ck_assert(receipt.length == UINT64_C(0x1112131415161718));
	ck_assert_int_eq(memcmp(receipt.stateid, wire + 24, 16), 0);
	ck_assert_int_eq(memcmp(receipt.deviceid, wire + 44, 16), 0);
	ck_assert_uint_eq(receipt.status, NFS4ERR_IO);
	ck_assert_uint_eq(receipt.opnum, OP_CHUNK_READ);
	xdr_free((xdrproc_t)xdr_ffv2_layoutreturn4, (caddr_t)&returned);
}
END_TEST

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

static uint8_t *fixture_trusted_other(struct fixture *f, uint8_t fill)
{
	uint8_t pattern[12];
	uint8_t *found = NULL;

	memset(pattern, fill, sizeof(pattern));
	for (size_t i = 4; i + sizeof(pattern) <= f->grant.body_len; i++) {
		if (memcmp(f->issued_body + i, pattern, sizeof(pattern)))
			continue;
		ck_assert_ptr_null(found);
		found = f->issued_body + i;
	}
	ck_assert_ptr_nonnull(found);
	return found;
}

START_TEST(test_trusted_token_cursor_plan_is_monotonic_and_atomic)
{
	struct reffs_v4_trusted_token_cursor current = {
		.issuer_id = { 7 },
		.next_other = { [11] = 1 },
	};
	struct reffs_v4_trusted_token_cursor next, prior;
	uint8_t common[16] = { [4] = 0x10 };
	uint8_t token[16], token_before[16];

	memset(&next, 0xa5, sizeof(next));
	memset(token, 0xa5, sizeof(token));
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&current, common,
							  &next, token),
			 0);
	ck_assert_uint_eq(current.next_other[11], 1);
	ck_assert_uint_eq(next.issuer_id[0], 7);
	ck_assert_uint_eq(next.next_other[11], 2);
	for (size_t i = 0; i < 4; i++)
		ck_assert_uint_eq(token[i], 0);
	ck_assert_uint_eq(token[15], 1);
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&next, common, &next,
							  token),
			 0);
	ck_assert_uint_eq(token[15], 2);
	ck_assert_uint_eq(next.next_other[11], 3);

	/* Skipping an associated common token carries in big-endian order. */
	memset(current.next_other, 0, sizeof(current.next_other));
	current.next_other[11] = 0xff;
	memset(common + 4, 0, 12);
	common[15] = 0xff;
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&current, common,
							  &next, token),
			 0);
	ck_assert_uint_eq(token[14], 1);
	ck_assert_uint_eq(token[15], 0);
	ck_assert_uint_eq(next.next_other[10], 1);
	ck_assert_uint_eq(next.next_other[11], 1);

	memset(&next, 0xa5, sizeof(next));
	memset(token, 0xa5, sizeof(token));
	prior = next;
	memcpy(token_before, token, sizeof(token));
#define REFUSE_CURSOR(error)                                              \
	do {                                                              \
		ck_assert_int_eq(reffs_v4_trusted_token_next_plan(        \
					 &current, common, &next, token), \
				 (error));                                \
		ck_assert_mem_eq(&next, &prior, sizeof(next));            \
		ck_assert_mem_eq(token, token_before, sizeof(token));     \
	} while (0)
	memset(current.issuer_id, 0, sizeof(current.issuer_id));
	REFUSE_CURSOR(-EINVAL);
	current.issuer_id[0] = 7;
	memset(current.next_other, 0, sizeof(current.next_other));
	REFUSE_CURSOR(-EINVAL);
	memset(current.next_other, 0xff, sizeof(current.next_other));
	REFUSE_CURSOR(-ENOSPC);
	current.next_other[11] = 0xfe;
	memset(common + 4, 0, 12);
	common[4] = 0x10;
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&current, common,
							  &next, token),
			 0);
	ck_assert_uint_eq(token[15], 0xfe);
	ck_assert_uint_eq(next.next_other[11], 0xff);
	current = next;
	memset(&next, 0xa5, sizeof(next));
	memset(token, 0xa5, sizeof(token));
	prior = next;
	memcpy(token_before, token, sizeof(token));
	REFUSE_CURSOR(-ENOSPC);
	current.next_other[11] = 0xfe;
	memset(common + 4, 0xff, 12);
	common[15] = 0xfe;
	REFUSE_CURSOR(-ENOSPC);
	memset(common + 4, 0, 12);
	REFUSE_CURSOR(-EINVAL);
	memset(common + 4, 0xff, 12);
	REFUSE_CURSOR(-EINVAL);
#undef REFUSE_CURSOR
	current.next_other[11] = 1;
	memset(common + 4, 0, 12);
	common[4] = 0x10;
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(NULL, common, &next,
							  token),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&current, NULL, &next,
							  token),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&current, common,
							  NULL, token),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_token_next_plan(&current, common,
							  &next, NULL),
			 -EINVAL);
}
END_TEST

START_TEST(test_trusted_cursor_record_exact_codec)
{
	static const uint8_t seal[32] = {
		0x4f, 0x6d, 0x3f, 0x56, 0x49, 0x77, 0x9b, 0xff,
		0x35, 0xbe, 0xce, 0x73, 0xe3, 0x64, 0x6b, 0xac,
		0xd0, 0x24, 0xac, 0x69, 0x58, 0x2a, 0xf3, 0x6d,
		0x64, 0xdc, 0x26, 0x3c, 0xb4, 0x52, 0x95, 0xb3,
	};
	struct reffs_v4_trusted_cursor_record input = {
		.cursor = { .issuer_id = { 1 }, .next_other = { [11] = 1 } },
		.store_id = { 2 },
		.super_id = { 3 },
	};
	struct reffs_v4_trusted_cursor_record actual, before;
	uint8_t bytes[REFFS_V4_TRUSTED_CURSOR_RECORD_LEN], saved[sizeof(bytes)];
	uint8_t valid[sizeof(bytes)];
	size_t written = 99;

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(saved, bytes, sizeof(saved));
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes) - 1, &written),
			 -ENOSPC);
	ck_assert_uint_eq(written, 99);
	ck_assert_mem_eq(bytes, saved, sizeof(bytes));
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_mem_eq(bytes, "FFV2TOK1", 8);
	ck_assert_uint_eq(bytes[11], 1);
	ck_assert_uint_eq(bytes[15], sizeof(bytes));
	ck_assert_mem_eq(bytes + REFFS_V4_TRUSTED_CURSOR_BODY_LEN, seal,
			 sizeof(seal));
	memcpy(valid, bytes, sizeof(valid));
	memset(&actual, 0xa5, sizeof(actual));
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(bytes, sizeof(bytes),
							&actual),
			 0);
	ck_assert_mem_eq(&actual, &input, sizeof(input));
	before = actual;
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(
				 bytes, sizeof(bytes) - 1, &actual),
			 -EINVAL);
	ck_assert_mem_eq(&actual, &before, sizeof(actual));
	bytes[11] = 2;
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(bytes, sizeof(bytes),
							&actual),
			 -EBADMSG);
	ck_assert_mem_eq(&actual, &before, sizeof(actual));
	bytes[11] = 1;
	bytes[15] = 0;
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(bytes, sizeof(bytes),
							&actual),
			 -EBADMSG);
	ck_assert_mem_eq(&actual, &before, sizeof(actual));
	bytes[15] = sizeof(bytes);
	bytes[64]++;
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(bytes, sizeof(bytes),
							&actual),
			 -EBADMSG);
	ck_assert_mem_eq(&actual, &before, sizeof(actual));
	for (size_t i = 0; i < 3; i++) {
		const size_t offset = i == 0 ? 32 : i == 1 ? 48 : 64;
		const size_t length = i == 2 ? 12 : 16;

		memcpy(bytes, valid, sizeof(bytes));
		memset(bytes + offset, 0, length);
		ck_assert_ptr_nonnull(
			SHA256(bytes, REFFS_V4_TRUSTED_CURSOR_BODY_LEN,
			       bytes + REFFS_V4_TRUSTED_CURSOR_BODY_LEN));
		ck_assert_int_eq(reffs_v4_trusted_cursor_decode(
					 bytes, sizeof(bytes), &actual),
				 -EBADMSG);
		ck_assert_mem_eq(&actual, &before, sizeof(actual));
	}
	memcpy(bytes, valid, sizeof(bytes));
	memset(bytes + 16, 0, 16);
	ck_assert_ptr_nonnull(SHA256(bytes, REFFS_V4_TRUSTED_CURSOR_BODY_LEN,
				     bytes + REFFS_V4_TRUSTED_CURSOR_BODY_LEN));
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(bytes, sizeof(bytes),
							&actual),
			 -EBADMSG);
	ck_assert_mem_eq(&actual, &before, sizeof(actual));

	memset(bytes, 0xa5, sizeof(bytes));
	memcpy(saved, bytes, sizeof(saved));
	memset(input.cursor.issuer_id, 0, 16);
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes), &written),
			 -EINVAL);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_mem_eq(bytes, saved, sizeof(bytes));
	input.cursor.issuer_id[0] = 1;
	memset(input.store_id, 0, 16);
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes), &written),
			 -EINVAL);
	input.store_id[0] = 2;
	memset(input.super_id, 0, 16);
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes), &written),
			 -EINVAL);
	input.super_id[0] = 3;
	memset(input.cursor.next_other, 0, 12);
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes), &written),
			 -EINVAL);
	ck_assert_uint_eq(written, sizeof(bytes));
	ck_assert_mem_eq(bytes, saved, sizeof(bytes));
	memset(input.cursor.next_other, 0xff, 12);
	ck_assert_int_eq(reffs_v4_trusted_cursor_encode(
				 &input, bytes, sizeof(bytes), &written),
			 0);
	ck_assert_int_eq(reffs_v4_trusted_cursor_decode(bytes, sizeof(bytes),
							&actual),
			 0);
	ck_assert_mem_eq(&actual, &input, sizeof(input));
}
END_TEST

START_TEST(test_trusted_cursor_recovery_scope_and_floor)
{
	struct reffs_v4_trusted_cursor_record record = {
		.cursor = { .issuer_id = { 1 }, .next_other = { [11] = 1 } },
		.store_id = { 2 },
		.super_id = { 3 },
	};
	struct reffs_v4_trusted_cursor_scope scope = {
		.issuer_id = { 1 },
		.store_id = { 2 },
		.super_id = { 3 },
	};
	struct reffs_v4_trusted_cursor_record saved_record = record;
	struct reffs_v4_trusted_cursor_scope saved_scope;

	ck_assert_int_eq(
		reffs_v4_trusted_cursor_recovery_check(&record, &scope), 0);
	scope.minimum_next_other[11] = 1;
	ck_assert_int_eq(
		reffs_v4_trusted_cursor_recovery_check(&record, &scope), 0);
	scope.minimum_next_other[11] = 2;
	saved_scope = scope;
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record,
								&scope),
			 -ESTALE);
	ck_assert_mem_eq(&record, &saved_record, sizeof(record));
	ck_assert_mem_eq(&scope, &saved_scope, sizeof(scope));
	record.cursor.next_other[11] = 2;
	ck_assert_int_eq(
		reffs_v4_trusted_cursor_recovery_check(&record, &scope), 0);
	record.cursor.next_other[11] = 1;
	scope.minimum_next_other[11] = 0;

	scope.issuer_id[0] = 4;
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record,
								&scope),
			 -EXDEV);
	scope.issuer_id[0] = 1;
	scope.store_id[0] = 4;
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record,
								&scope),
			 -EXDEV);
	scope.store_id[0] = 2;
	scope.super_id[0] = 4;
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record,
								&scope),
			 -EXDEV);
	scope.super_id[0] = 3;
	ck_assert_mem_eq(&record, &saved_record, sizeof(record));

	memset(scope.issuer_id, 0, sizeof(scope.issuer_id));
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record,
								&scope),
			 -EINVAL);
	scope.issuer_id[0] = 1;
	memset(record.cursor.next_other, 0, sizeof(record.cursor.next_other));
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record,
								&scope),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(NULL, &scope),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_cursor_recovery_check(&record, NULL),
			 -EINVAL);
}
END_TEST

START_TEST(test_trusted_issued_members_have_distinct_non_special_tokens)
{
	struct fixture f;
	uint8_t *other;

	fixture_init(&f, 2);
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant), 0);
	other = fixture_trusted_other(&f, 0x30);
	other[-1] = 1; /* Nonzero trusted seqid. */
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant),
			 -EBADMSG);

	fixture_init(&f, 2);
	other = fixture_trusted_other(&f, 0x30);
	memset(other, 0, 12);
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant),
			 -EBADMSG);

	fixture_init(&f, 2);
	other = fixture_trusted_other(&f, 0x30);
	memset(other, 0xff, 12);
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant),
			 -EBADMSG);

	fixture_init(&f, 2);
	other = fixture_trusted_other(&f, 0x30);
	memcpy(f.grant.stateid + 4, other, 12);
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant),
			 -EBADMSG);

	fixture_init(&f, 2);
	other = fixture_trusted_other(&f, 0x31);
	memset(other, 0x30, 12); /* Distinct devices cannot reuse a token. */
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant),
			 -EBADMSG);

	fixture_init_coding(&f, 2, FFV2_ENCODING_PASSTHROUGH);
	ck_assert_int_eq(reffs_v4_issued_layout_body_supported(&f.grant), 0);
}
END_TEST

START_TEST(test_trusted_grant_plan_extracts_exact_members_atomically)
{
	struct fixture f;
	struct reffs_v4_trusted_grant_entry entries[2];
	struct reffs_v4_trusted_grant_entry before[2];
	size_t count = 99;

	fixture_init(&f, 2);
	memset(entries, 0xa5, sizeof(entries));
	memcpy(before, entries, sizeof(before));
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(NULL, entries, 2, &count),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, NULL, 2, &count),
			 -EINVAL);
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     NULL),
			 -EINVAL);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 1,
						     &count),
			 -ENOSPC);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));
	ck_assert_int_eq(
		reffs_v4_trusted_grant_plan(&f.grant, entries, 2, &count), 0);
	ck_assert_uint_eq(count, 2);
	for (size_t i = 0; i < count; i++) {
		ck_assert_uint_eq(entries[i].deviceid[0], 0x20 + i);
		ck_assert_uint_eq(entries[i].stateid[0], 0);
		ck_assert_uint_eq(entries[i].stateid[4], 0x30 + i);
		ck_assert_uint_eq(entries[i].client_tag, 1);
		ck_assert_uint_eq(entries[i].filehandle_len, 1);
		ck_assert_uint_eq(entries[i].filehandle[0], i + 1);
	}
	ck_assert_mem_ne(entries[0].stateid + 4, entries[1].stateid + 4, 12);

	memset(entries, 0xa5, sizeof(entries));
	count = 99;
	f.grant.body_len--;
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));

	fixture_init(&f, 2);
	/* XDR mirror count is one word; client tag is mirror word six. */
	ck_assert_uint_eq(f.issued_body[24], 0);
	ck_assert_uint_eq(f.issued_body[27], 1);
	memset(f.issued_body + 24, 0xff, 4);
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));

	fixture_init(&f, 2);
	memset(fixture_trusted_other(&f, 0x31), 0x30, 12);
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));

	fixture_init(&f, 2);
	memset(f.grant.stateid + 4, 0, 12);
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));

	fixture_init_coding(&f, 2, FFV2_ENCODING_PASSTHROUGH);
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     &count),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(count, 99);
	ck_assert_mem_eq(entries, before, sizeof(entries));
}
END_TEST

START_TEST(test_trusted_grant_plan_preserves_exact_handle_and_padding)
{
	struct fixture f;
	struct reffs_v4_trusted_grant_entry entries[2], prior[2];
	uint8_t *other;
	size_t count = 99;

	fixture_init(&f, 2);
	other = fixture_trusted_other(&f, 0x30);
	/* The XDR opaque length follows the 12-byte stateid other. */
	ck_assert_uint_eq(other[15], 1);
	other[15] = 2;
	other[17] = 0x7b; /* second handle byte, formerly padding */
	ck_assert_int_eq(
		reffs_v4_trusted_grant_plan(&f.grant, entries, 2, &count), 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_uint_eq(entries[0].filehandle_len, 2);
	ck_assert_uint_eq(entries[0].filehandle[0], 1);
	ck_assert_uint_eq(entries[0].filehandle[1], 0x7b);
	memcpy(prior, entries, sizeof(prior));
	other[18] = 1; /* nonzero XDR padding is not a handle byte */
	ck_assert_int_eq(reffs_v4_trusted_grant_plan(&f.grant, entries, 2,
						     &count),
			 -EBADMSG);
	ck_assert_uint_eq(count, 2);
	ck_assert_mem_eq(entries, prior, sizeof(prior));
}
END_TEST

static int bind_fixture(const struct fixture *f, unsigned int count)
{
	return reffs_v4_grant_return_bind(&f->grant, &f->batch, f->raw_body,
					  f->raw_length, f->receipts, count,
					  count * 32);
}

static int select_fixture(const struct fixture *f,
			  const struct reffs_v4_issued_layout *grants,
			  size_t grant_count, uint64_t *serial)
{
	return reffs_v4_grant_return_select(grants, grant_count, &f->batch,
					    f->raw_body, f->raw_length,
					    f->receipts, f->batch.receipt_count,
					    f->batch.receipt_count * 32,
					    serial);
}

START_TEST(test_collect_raw_return_receipts_bind)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch batch;
	struct reffs_v4_ioerr_receipt receipts[32];
	uint8_t seals[32 * 32];
	const unsigned int counts[] = { 1, 2, 32 };

	for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
		unsigned int count = counts[c];
		fixture_init(&f, count);
		batch = f.batch;
		memset(batch.raw_body_digest, 0, sizeof(batch.raw_body_digest));
		batch.receipt_count = 0;
		batch.receipt_seals = NULL;
		memset(receipts, 0, sizeof(receipts));
		memset(seals, 0, sizeof(seals));
		ck_assert_int_eq(reffs_v4_grant_return_collect(
					 f.raw_body, f.raw_length, &batch,
					 receipts, 32, seals, sizeof(seals)),
				 0);
		ck_assert_uint_eq(batch.receipt_count, count);
		ck_assert_ptr_eq(batch.receipt_seals, seals);
		ck_assert_int_eq(memcmp(batch.raw_body_digest,
					f.batch.raw_body_digest, 32),
				 0);
		ck_assert_int_eq(memcmp(seals, f.seals, count * 32), 0);
		for (unsigned int i = 0; i < count; i++)
			ck_assert_int_eq(memcmp(&receipts[i], &f.receipts[i],
						sizeof(receipts[i])),
					 0);
		ck_assert_int_eq(
			reffs_v4_grant_return_bind(&f.grant, &batch, f.raw_body,
						   f.raw_length, receipts,
						   count, count * 32),
			0);
	}
}
END_TEST

static void assert_collect_refusal_unchanged(struct fixture *f,
					     size_t raw_length,
					     size_t receipt_capacity,
					     size_t seal_capacity, int expected)
{
	struct reffs_v4_ioerr_batch batch = f->batch;
	struct reffs_v4_ioerr_batch before;
	struct reffs_v4_ioerr_receipt receipts[32];
	uint8_t seals[32 * 32];
	uint8_t receipt_bytes[sizeof(receipts)];
	uint8_t seal_bytes[sizeof(seals)];

	memset(batch.raw_body_digest, 0x44, sizeof(batch.raw_body_digest));
	batch.receipt_count = 9;
	before = batch;
	memset(receipts, 0x55, sizeof(receipts));
	memset(seals, 0x66, sizeof(seals));
	memcpy(receipt_bytes, receipts, sizeof(receipts));
	memcpy(seal_bytes, seals, sizeof(seals));
	ck_assert_int_eq(reffs_v4_grant_return_collect(
				 f->raw_body, raw_length, &batch, receipts,
				 receipt_capacity, seals, seal_capacity),
			 expected);
	ck_assert_int_eq(memcmp(&batch, &before, sizeof(batch)), 0);
	ck_assert_int_eq(memcmp(receipts, receipt_bytes, sizeof(receipts)), 0);
	ck_assert_int_eq(memcmp(seals, seal_bytes, sizeof(seals)), 0);
}

START_TEST(test_collect_refusals_preserve_outputs)
{
	struct fixture f;
	uint8_t saved;

	fixture_init(&f, 2);
	assert_collect_refusal_unchanged(&f, f.raw_length - 1, 32,
					 sizeof(f.seals), -EBADMSG);
	assert_collect_refusal_unchanged(&f, f.raw_length, 1, sizeof(f.seals),
					 -ENOSPC);
	assert_collect_refusal_unchanged(&f, f.raw_length, 32, 32, -ENOSPC);
	f.raw_body[f.raw_length] = 0;
	assert_collect_refusal_unchanged(&f, f.raw_length + 1, 32,
					 sizeof(f.seals), -EBADMSG);
	saved = f.raw_body[3];
	f.raw_body[3] = 0;
	assert_collect_refusal_unchanged(&f, f.raw_length, 32, sizeof(f.seals),
					 -EBADMSG);
	f.raw_body[3] = saved;
	saved = f.raw_body[39];
	f.raw_body[39] = 33; /* first error's device count exceeds the bound */
	assert_collect_refusal_unchanged(&f, f.raw_length, 32, sizeof(f.seals),
					 -EBADMSG);
	f.raw_body[39] = saved;
	saved = f.raw_body[59];
	f.raw_body[59] = 0; /* first device status, now NFS4_OK */
	assert_collect_refusal_unchanged(&f, f.raw_length, 32, sizeof(f.seals),
					 -EBADMSG);
	f.raw_body[59] = saved;
	saved = f.raw_body[f.raw_length - 1];
	f.raw_body[f.raw_length - 1] = 1; /* unsupported stats array */
	assert_collect_refusal_unchanged(&f, f.raw_length, 32, sizeof(f.seals),
					 -EOPNOTSUPP);
	f.raw_body[f.raw_length - 1] = saved;
}
END_TEST

START_TEST(test_prepare_collects_and_selects_atomically)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch batch;
	struct reffs_v4_ioerr_receipt receipts[32];
	uint8_t seals[32 * 32];
	const unsigned int counts[] = { 1, 2, 32 };

	for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); c++) {
		unsigned int count = counts[c];

		fixture_init(&f, count);
		batch = f.batch;
		batch.grant_serial = 0;
		batch.receipt_count = 0;
		batch.receipt_seals = NULL;
		memset(batch.raw_body_digest, 0, sizeof(batch.raw_body_digest));
		memset(receipts, 0, sizeof(receipts));
		memset(seals, 0, sizeof(seals));
		ck_assert_int_eq(reffs_v4_grant_return_prepare(
					 &f.grant, 1, f.raw_body, f.raw_length,
					 &batch, receipts, 32, seals,
					 sizeof(seals)),
				 0);
		ck_assert_uint_eq(batch.grant_serial, f.grant.grant_serial);
		ck_assert_uint_eq(batch.receipt_count, count);
		ck_assert_ptr_eq(batch.receipt_seals, seals);
		ck_assert_int_eq(memcmp(batch.raw_body_digest,
					f.batch.raw_body_digest, 32),
				 0);
		ck_assert_int_eq(memcmp(seals, f.seals, count * 32), 0);
		for (unsigned int i = 0; i < count; i++)
			ck_assert_int_eq(memcmp(&receipts[i], &f.receipts[i],
						sizeof(receipts[i])),
					 0);
		ck_assert_int_eq(
			reffs_v4_grant_return_bind(&f.grant, &batch, f.raw_body,
						   f.raw_length, receipts,
						   count, count * 32),
			0);
	}
}
END_TEST

static void
assert_prepare_refusal_unchanged(const struct fixture *f,
				 const struct reffs_v4_issued_layout *grants,
				 size_t grant_count, size_t raw_length,
				 size_t receipt_capacity, int expected)
{
	struct reffs_v4_ioerr_batch batch = f->batch, before;
	struct reffs_v4_ioerr_receipt receipts[32];
	uint8_t seals[32 * 32];
	uint8_t receipt_bytes[sizeof(receipts)];
	uint8_t seal_bytes[sizeof(seals)];

	batch.grant_serial = 0;
	batch.receipt_count = 9;
	memset(batch.raw_body_digest, 0x44, sizeof(batch.raw_body_digest));
	before = batch;
	memset(receipts, 0x55, sizeof(receipts));
	memset(seals, 0x66, sizeof(seals));
	memcpy(receipt_bytes, receipts, sizeof(receipts));
	memcpy(seal_bytes, seals, sizeof(seals));
	ck_assert_int_eq(reffs_v4_grant_return_prepare(
				 grants, grant_count, f->raw_body, raw_length,
				 &batch, receipts, receipt_capacity, seals,
				 sizeof(seals)),
			 expected);
	ck_assert_int_eq(memcmp(&batch, &before, sizeof(batch)), 0);
	ck_assert_int_eq(memcmp(receipts, receipt_bytes, sizeof(receipts)), 0);
	ck_assert_int_eq(memcmp(seals, seal_bytes, sizeof(seals)), 0);
}

START_TEST(test_prepare_refuses_ambiguous_bad_body_and_capacity)
{
	struct fixture f;
	struct reffs_v4_issued_layout grants[2];

	fixture_init(&f, 2);
	grants[0] = f.grant;
	grants[1] = f.grant;
	grants[1].grant_serial++;
	assert_prepare_refusal_unchanged(&f, grants, 2, f.raw_length, 32,
					 -EEXIST);
	grants[1].clientid++;
	assert_prepare_refusal_unchanged(&f, grants, 2, f.raw_length - 1, 32,
					 -EBADMSG);
	assert_prepare_refusal_unchanged(&f, grants, 2, f.raw_length, 1,
					 -ENOSPC);
	grants[0].body_len--;
	assert_prepare_refusal_unchanged(&f, grants, 2, f.raw_length, 32,
					 -EBADMSG);
}
END_TEST

START_TEST(test_select_unique_return_identity)
{
	struct fixture f;
	struct reffs_v4_issued_layout grants[2];
	uint64_t serial = 99;

	fixture_init(&f, 2);
	f.batch.grant_serial =
		0; /* This field is absent from the wire return. */
	grants[0] = f.grant;
	grants[0].clientid++;
	grants[0].grant_serial = 7;
	grants[1] = f.grant;
	ck_assert_int_eq(select_fixture(&f, grants, 2, &serial), 0);
	ck_assert_uint_eq(serial, f.grant.grant_serial);
	ck_assert_uint_eq(f.batch.grant_serial, 0);
	ck_assert_int_eq(select_fixture(&f, grants, 0, &serial), -EINVAL);
	ck_assert_uint_eq(serial, f.grant.grant_serial);
}
END_TEST

START_TEST(test_select_refuses_missing_ambiguous_and_bad_body)
{
	struct fixture f;
	struct reffs_v4_issued_layout grants[2];
	uint64_t serial = 99;

	fixture_init(&f, 1);
	f.batch.grant_serial = 0;
	grants[0] = f.grant;
	grants[1] = f.grant;
	grants[1].grant_serial++;
	ck_assert_int_eq(select_fixture(&f, grants, 2, &serial), -EEXIST);
	ck_assert_uint_eq(serial, 99);
	grants[0].clientid++;
	ck_assert_int_eq(select_fixture(&f, grants, 2, &serial), 0);
	ck_assert_uint_eq(serial, grants[1].grant_serial);
	serial = 99;
	grants[1].clientid++;
	ck_assert_int_eq(select_fixture(&f, grants, 2, &serial), -ENOENT);
	ck_assert_uint_eq(serial, 99);
	grants[0] = f.grant;
	grants[0].body_len++;
	ck_assert_int_eq(select_fixture(&f, grants, 1, &serial), -EBADMSG);
	ck_assert_uint_eq(serial, 99);
	grants[0] = f.grant;
	grants[0].encoding = FFV2_ENCODING_XOR_PARITY;
	ck_assert_int_eq(select_fixture(&f, grants, 1, &serial), -EOPNOTSUPP);
	ck_assert_uint_eq(serial, 99);
	grants[0] = f.grant;
	f.batch.raw_body_digest[0] ^= 1;
	ck_assert_int_eq(select_fixture(&f, grants, 1, &serial), -EBADMSG);
	ck_assert_uint_eq(serial, 99);
	f.batch.raw_body_digest[0] ^= 1;
	f.batch.grant_serial = f.grant.grant_serial;
	ck_assert_int_eq(select_fixture(&f, grants, 1, &serial), -EINVAL);
	ck_assert_uint_eq(serial, 99);
}
END_TEST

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

static void publish_grant(const struct fixture *f)
{
	bool linked = false;

	ck_assert_int_eq(reffs_v4_issued_layout_publish_at(stage_dirfd,
							   "stage-grant",
							   &f->grant, &linked),
			 0);
	ck_assert(linked);
}

START_TEST(test_select_from_sealed_grant_inventory)
{
	struct fixture f;
	struct reffs_v4_issued_layout grants[2] = { 0 };
	uint8_t bodies[2 * REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	size_t count = 99;
	uint64_t serial = 99;

	fixture_init(&f, 1);
	f.grant.clientid++;
	publish_grant(&f);
	f.grant.clientid--;
	f.grant.grant_serial++;
	publish_grant(&f);
	f.batch.grant_serial = 0;
	ck_assert_int_eq(reffs_v4_issued_layout_scan_at(
				 stage_dirfd, f.grant.store_id,
				 f.grant.super_id, f.grant.file_id,
				 f.grant.inode_no, grants, 2, bodies,
				 sizeof(bodies), &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_int_eq(select_fixture(&f, grants, count, &serial), 0);
	ck_assert_uint_eq(serial, f.grant.grant_serial);
}
END_TEST

static void assert_receipt_exists(const struct reffs_v4_ioerr_receipt *receipt)
{
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	char from_seal[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	struct reffs_v4_ioerr_receipt readback = { 0 };
	uint8_t encoded[REFFS_V4_IOERR_RECEIPT_LEN];

	ck_assert_int_eq(
		reffs_v4_ioerr_receipt_name(receipt, name, sizeof(name)), 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_encode(receipt, encoded,
						       sizeof(encoded)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name_from_seal(
				 encoded + 128, from_seal, sizeof(from_seal)),
			 0);
	ck_assert_str_eq(name, from_seal);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_read_at(
				 stage_dirfd, name, receipt->store_id,
				 receipt->super_id, receipt->file_id,
				 receipt->inode_no, &readback),
			 0);
	ck_assert_uint_eq(readback.status, receipt->status);
}

START_TEST(test_stage_cold_one_two_and_exact_retry)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch readback;
	struct reffs_v4_ioerr_receipt cold_receipts[32];
	uint8_t seals[32 * 32];
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	const unsigned int counts[] = { 1, 2, 32 };
	bool linked;

	for (size_t selected = 0; selected < 3; selected++) {
		unsigned int count = counts[selected];
		fixture_init(&f, count);
		f.grant.grant_serial = count;
		f.batch.grant_serial = count;
		publish_grant(&f);
		linked = false;
		ck_assert_int_eq(reffs_v4_grant_return_stage_at(
					 stage_dirfd, "stage-return", &f.batch,
					 f.raw_body, f.raw_length, f.receipts,
					 count, &linked),
				 0);
		ck_assert(linked);
		for (unsigned int i = 0; i < count; i++)
			assert_receipt_exists(&f.receipts[i]);
		ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, name,
							   sizeof(name)),
				 0);
		ck_assert_int_eq(reffs_v4_ioerr_batch_read_at(
					 stage_dirfd, name, f.batch.store_id,
					 f.batch.super_id, f.batch.file_id,
					 f.batch.inode_no, 4096, &readback,
					 seals, count),
				 0);
		ck_assert_uint_eq(readback.grant_serial, count);
		ck_assert_mem_eq(seals, f.seals, count * 32);
		memset(&readback, 0, sizeof(readback));
		memset(cold_receipts, 0, sizeof(cold_receipts));
		memset(seals, 0, sizeof(seals));
		ck_assert_int_eq(reffs_v4_grant_return_recover_at(
					 stage_dirfd, name, f.batch.store_id,
					 f.batch.super_id, f.batch.file_id,
					 f.batch.inode_no, 4096, &readback,
					 seals, count * 32, cold_receipts,
					 count),
				 0);
		ck_assert_uint_eq(readback.receipt_count, count);
		ck_assert_ptr_eq(readback.receipt_seals, seals);
		ck_assert_mem_eq(seals, f.seals, count * 32);
		for (unsigned int i = 0; i < count; i++)
			ck_assert_uint_eq(cold_receipts[i].status,
					  f.receipts[i].status);
		linked = true;
		ck_assert_int_eq(reffs_v4_grant_return_stage_at(
					 stage_dirfd, "stage-retry", &f.batch,
					 f.raw_body, f.raw_length, f.receipts,
					 count, &linked),
				 0);
		ck_assert(!linked);
	}
}
END_TEST

START_TEST(test_prepare_stage_cold_one_two_and_thirty_two)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch batch, recovered;
	struct reffs_v4_ioerr_receipt receipts[32], cold[32];
	uint8_t seals[32 * 32], cold_seals[32 * 32];
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	const unsigned int counts[] = { 1, 2, 32 };
	bool linked;

	for (size_t selected = 0; selected < 3; selected++) {
		unsigned int count = counts[selected];

		fixture_init(&f, count);
		f.grant.grant_serial = count;
		f.batch.grant_serial = count;
		publish_grant(&f);
		batch = f.batch;
		batch.grant_serial = 0;
		batch.receipt_count = 0;
		batch.receipt_seals = NULL;
		memset(batch.raw_body_digest, 0, sizeof(batch.raw_body_digest));
		linked = false;
		ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
					 stage_dirfd, "joined-return", &f.grant,
					 1, f.raw_body, f.raw_length, &batch,
					 receipts, count, seals, count * 32,
					 &linked),
				 0);
		ck_assert(linked);
		ck_assert_uint_eq(batch.grant_serial, count);
		ck_assert_uint_eq(batch.receipt_count, count);
		ck_assert_ptr_eq(batch.receipt_seals, seals);
		ck_assert_mem_eq(seals, f.seals, count * 32);
		for (unsigned int i = 0; i < count; i++)
			ck_assert_mem_eq(&receipts[i], &f.receipts[i],
					 sizeof(receipts[i]));
		ck_assert_int_eq(reffs_v4_ioerr_batch_name(&batch, name,
							   sizeof(name)),
				 0);
		ck_assert_int_eq(reffs_v4_grant_return_recover_at(
					 stage_dirfd, name, batch.store_id,
					 batch.super_id, batch.file_id,
					 batch.inode_no, 4096, &recovered,
					 cold_seals, count * 32, cold, count),
				 0);
		ck_assert_uint_eq(recovered.receipt_count, count);
		ck_assert_mem_eq(cold_seals, seals, count * 32);
	}
}
END_TEST

START_TEST(test_prepare_stage_receipt_sync_retry)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch batch, before, recovered;
	struct reffs_v4_ioerr_receipt receipt, cold;
	uint8_t seal[32], cold_seal[32];
	uint8_t unchanged_receipt[sizeof(receipt)];
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked = true;

	fixture_init(&f, 1);
	publish_grant(&f);
	batch = f.batch;
	batch.grant_serial = 0;
	batch.receipt_count = 0;
	batch.receipt_seals = NULL;
	memset(batch.raw_body_digest, 0, sizeof(batch.raw_body_digest));
	before = batch;
	memset(&receipt, 0xa5, sizeof(receipt));
	memset(unchanged_receipt, 0xa5, sizeof(unchanged_receipt));
	memset(seal, 0xa5, sizeof(seal));
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, batch_name,
						   sizeof(batch_name)),
			 0);
	fail_receipt_directory_sync = true;
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "receipt-sync", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, &receipt, 1,
				 seal, sizeof(seal), &linked),
			 -EIO);
	ck_assert(!linked); /* receipt visible, batch not linked */
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	ck_assert_mem_eq(&receipt, unchanged_receipt, sizeof(receipt));
	ck_assert_uint_eq(seal[0], 0xa5);
	assert_receipt_exists(&f.receipts[0]);
	ck_assert_int_eq(faccessat(stage_dirfd, batch_name, F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);

	fail_receipt_directory_sync = false;
	linked = false;
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "receipt-retry", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, &receipt, 1,
				 seal, sizeof(seal), &linked),
			 0);
	ck_assert(linked);
	ck_assert_mem_eq(&receipt, &f.receipts[0], sizeof(receipt));
	ck_assert_mem_eq(seal, f.seals, sizeof(seal));
	ck_assert_int_eq(reffs_v4_grant_return_recover_at(
				 stage_dirfd, batch_name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &recovered, cold_seal, sizeof(cold_seal),
				 &cold, 1),
			 0);
	ck_assert_uint_eq(recovered.receipt_count, 1);
	ck_assert_mem_eq(cold_seal, seal, sizeof(seal));
	ck_assert_mem_eq(&cold, &receipt, sizeof(cold));
}
END_TEST

START_TEST(test_prepare_stage_refusal_and_link_uncertainty)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch batch, before, recovered;
	struct reffs_v4_ioerr_receipt receipts[2], cold[2];
	uint8_t seals[64], cold_seals[64];
	uint8_t expected_receipts[sizeof(receipts)];
	uint8_t expected_seals[sizeof(seals)];
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	char receipt_name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = true;

	fixture_init(&f, 2);
	publish_grant(&f);
	batch = f.batch;
	batch.grant_serial = 0;
	batch.receipt_count = 0;
	batch.receipt_seals = NULL;
	memset(batch.raw_body_digest, 0, sizeof(batch.raw_body_digest));
	before = batch;
	memset(receipts, 0xa5, sizeof(receipts));
	memset(seals, 0xa5, sizeof(seals));
	memcpy(expected_receipts, receipts, sizeof(receipts));
	memcpy(expected_seals, seals, sizeof(seals));
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, batch_name,
						   sizeof(batch_name)),
			 0);
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "joined-small", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, receipts, 2,
				 seals, 63, &linked),
			 -ENOSPC);
	ck_assert(!linked);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	ck_assert_mem_eq(receipts, expected_receipts, sizeof(receipts));
	ck_assert_mem_eq(seals, expected_seals, sizeof(seals));
	ck_assert_int_eq(faccessat(stage_dirfd, batch_name, F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	for (unsigned int i = 0; i < 2; i++) {
		ck_assert_int_eq(reffs_v4_ioerr_receipt_name(
					 &f.receipts[i], receipt_name,
					 sizeof(receipt_name)),
				 0);
		ck_assert_int_eq(faccessat(stage_dirfd, receipt_name, F_OK, 0),
				 -1);
		ck_assert_int_eq(errno, ENOENT);
	}
	linked = true;
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "joined-small-count", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, receipts, 1,
				 seals, sizeof(seals), &linked),
			 -ENOSPC);
	ck_assert(!linked);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	ck_assert_mem_eq(receipts, expected_receipts, sizeof(receipts));
	ck_assert_mem_eq(seals, expected_seals, sizeof(seals));
	ck_assert_int_eq(reffs_v4_issued_layout_name(&f.grant, grant_name,
						     sizeof(grant_name)),
			 0);
	ck_assert_int_eq(unlinkat(stage_dirfd, grant_name, 0), 0);
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "joined-missing", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, receipts, 2,
				 seals, sizeof(seals), &linked),
			 -ENOENT);
	ck_assert(!linked);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	ck_assert_mem_eq(receipts, expected_receipts, sizeof(receipts));
	ck_assert_mem_eq(seals, expected_seals, sizeof(seals));
	publish_grant(&f);
	fail_batch_directory_sync = true;
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "joined-sync", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, receipts, 2,
				 seals, sizeof(seals), &linked),
			 -EIO);
	ck_assert(linked);
	ck_assert_mem_eq(&batch, &before, sizeof(batch));
	ck_assert_mem_eq(receipts, expected_receipts, sizeof(receipts));
	ck_assert_mem_eq(seals, expected_seals, sizeof(seals));
	ck_assert_int_eq(faccessat(stage_dirfd, batch_name, F_OK, 0), 0);
	fail_batch_directory_sync = false;
	linked = true;
	ck_assert_int_eq(reffs_v4_grant_return_prepare_stage_at(
				 stage_dirfd, "joined-retry", &f.grant, 1,
				 f.raw_body, f.raw_length, &batch, receipts, 2,
				 seals, sizeof(seals), &linked),
			 0);
	ck_assert(!linked); /* exact existing batch, no new link */
	ck_assert_uint_eq(batch.grant_serial, f.batch.grant_serial);
	ck_assert_uint_eq(batch.receipt_count, 2);
	ck_assert_ptr_eq(batch.receipt_seals, seals);
	ck_assert_mem_eq(seals, f.seals, sizeof(seals));
	for (size_t i = 0; i < 2; i++)
		ck_assert_mem_eq(&receipts[i], &f.receipts[i],
				 sizeof(receipts[i]));
	ck_assert_int_eq(reffs_v4_grant_return_recover_at(
				 stage_dirfd, batch_name, batch.store_id,
				 batch.super_id, batch.file_id, batch.inode_no,
				 4096, &recovered, cold_seals,
				 sizeof(cold_seals), cold, 2),
			 0);
	ck_assert_uint_eq(recovered.receipt_count, 2);
	ck_assert_mem_eq(cold_seals, seals, sizeof(seals));
	for (size_t i = 0; i < 2; i++)
		ck_assert_mem_eq(&cold[i], &receipts[i], sizeof(cold[i]));
}
END_TEST

static void assert_recover_refused_unchanged(const struct fixture *f,
					     const char *name, int expected)
{
	struct reffs_v4_ioerr_batch out;
	struct reffs_v4_ioerr_receipt receipts[32];
	uint8_t seals[32 * 32];
	uint8_t all_a5[sizeof(out)];

	memset(&out, 0xa5, sizeof(out));
	memset(receipts, 0xa5, sizeof(receipts));
	memset(seals, 0xa5, sizeof(seals));
	memset(all_a5, 0xa5, sizeof(all_a5));
	ck_assert_int_eq(reffs_v4_grant_return_recover_at(
				 stage_dirfd, name, f->batch.store_id,
				 f->batch.super_id, f->batch.file_id,
				 f->batch.inode_no, 4096, &out, seals,
				 sizeof(seals), receipts, 32),
			 expected);
	ck_assert_mem_eq(&out, all_a5, sizeof(out));
	for (size_t i = 0; i < sizeof(seals); i++)
		ck_assert_uint_eq(seals[i], 0xa5);
	for (size_t i = 0; i < sizeof(receipts); i++)
		ck_assert_uint_eq(((const uint8_t *)receipts)[i], 0xa5);
}

static void publish_unchecked_batch(const struct fixture *f, char *name,
				    size_t capacity)
{
	bool linked;

	for (uint32_t i = 0; i < f->batch.receipt_count; i++) {
		ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
					 stage_dirfd, "stage-raw-receipt",
					 &f->receipts[i], &linked),
				 0);
	}
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f->batch, name, capacity),
			 0);
	ck_assert_int_eq(
		reffs_v4_ioerr_batch_publish_at(stage_dirfd, "stage-raw-batch",
						&f->batch, 4096, &linked),
		0);
}

START_TEST(test_recover_missing_and_changed_files_refuse)
{
	struct fixture f;
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char receipt_name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	bool linked;
	uint8_t zero = 0;
	int fd;

	fixture_init(&f, 1);
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-return", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, batch_name,
						   sizeof(batch_name)),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&f.receipts[0],
						     receipt_name,
						     sizeof(receipt_name)),
			 0);
	ck_assert_int_eq(unlinkat(stage_dirfd, receipt_name, 0), 0);
	assert_recover_refused_unchanged(&f, batch_name, -ENOENT);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 stage_dirfd, "stage-repair-receipt",
				 &f.receipts[0], &linked),
			 0);
	ck_assert_int_eq(reffs_v4_issued_layout_name(&f.grant, grant_name,
						     sizeof(grant_name)),
			 0);
	fd = openat(stage_dirfd, grant_name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, &zero, 1, 0), 1);
	ck_assert_int_eq(fsync(fd), 0);
	ck_assert_int_eq(close(fd), 0);
	assert_recover_refused_unchanged(&f, batch_name, -EINVAL);
}
END_TEST

START_TEST(test_recover_wrong_member_range_and_identity_refuse)
{
	struct fixture f;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];

	fixture_init(&f, 1);
	f.grant.grant_serial = 1;
	f.batch.grant_serial = 1;
	publish_grant(&f);
	f.receipts[0].deviceid[0] ^= 1;
	f.device_errors[0].de_deviceid[0] ^= 1;
	encode_return(&f, 1);
	publish_unchecked_batch(&f, name, sizeof(name));
	assert_recover_refused_unchanged(&f, name, -EBADMSG);

	fixture_init(&f, 1);
	f.grant.grant_serial = 2;
	f.batch.grant_serial = 2;
	publish_grant(&f);
	f.receipts[0].offset = 5000;
	f.ioerrs[0].ffv2ie_offset = 5000;
	encode_return(&f, 1);
	publish_unchecked_batch(&f, name, sizeof(name));
	assert_recover_refused_unchanged(&f, name, -EBADMSG);

	fixture_init(&f, 1);
	f.grant.grant_serial = 3;
	f.batch.grant_serial = 3;
	publish_grant(&f);
	f.batch.clientid++;
	publish_unchecked_batch(&f, name, sizeof(name));
	assert_recover_refused_unchanged(&f, name, -EBADMSG);
}
END_TEST

START_TEST(test_recover_small_output_refuses_unchanged)
{
	struct fixture f;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	struct reffs_v4_ioerr_batch out;
	struct reffs_v4_ioerr_receipt receipts[2];
	uint8_t seals[64];
	uint8_t expected_out[sizeof(out)];
	uint8_t expected_receipts[sizeof(receipts)];
	uint8_t expected_seals[sizeof(seals)];
	bool linked;

	fixture_init(&f, 2);
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-return", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 2,
				 &linked),
			 0);
	ck_assert_int_eq(
		reffs_v4_ioerr_batch_name(&f.batch, name, sizeof(name)), 0);
	memset(&out, 0xa5, sizeof(out));
	memset(receipts, 0xa5, sizeof(receipts));
	memset(seals, 0xa5, sizeof(seals));
	memset(expected_out, 0xa5, sizeof(expected_out));
	memset(expected_receipts, 0xa5, sizeof(expected_receipts));
	memset(expected_seals, 0xa5, sizeof(expected_seals));
	ck_assert_int_eq(reffs_v4_grant_return_recover_at(
				 stage_dirfd, name, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4096, &out, seals, 63,
				 receipts, 2),
			 -ENOSPC);
	ck_assert_mem_eq(&out, expected_out, sizeof(out));
	ck_assert_mem_eq(seals, expected_seals, sizeof(seals));
	ck_assert_mem_eq(receipts, expected_receipts, sizeof(receipts));
}
END_TEST

START_TEST(test_stage_refuses_before_publication)
{
	struct fixture f;
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	bool linked = true;

	fixture_init(&f, 1);
	publish_grant(&f);
	f.batch.clientid++;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-invalid", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	f.batch.clientid--;
	f.batch.grant_serial++;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-invalid", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 -ENOENT);
	ck_assert(!linked);
	f.batch.grant_serial--;
	f.receipts[0].deviceid[0] ^= 1;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-invalid", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	f.receipts[0].deviceid[0] ^= 1;
	f.raw_body[0] ^= 1;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-invalid", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&f.receipts[0], name,
						     sizeof(name)),
			 0);
	ck_assert_int_eq(faccessat(stage_dirfd, name, F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
}
END_TEST

START_TEST(test_stage_preserves_partial_files_and_sync_uncertainty)
{
	struct fixture f;
	char name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked = true;
	int fd;

	fixture_init(&f, 2);
	publish_grant(&f);
	fd = openat(stage_dirfd, "stage-return-receipt-01",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-return", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 2,
				 &linked),
			 -EEXIST);
	ck_assert(!linked);
	assert_receipt_exists(&f.receipts[0]);
	ck_assert_int_eq(
		reffs_v4_ioerr_batch_name(&f.batch, name, sizeof(name)), 0);
	ck_assert_int_eq(faccessat(stage_dirfd, name, F_OK, 0), -1);
	ck_assert_int_eq(errno, ENOENT);
	ck_assert_int_eq(unlinkat(stage_dirfd, "stage-return-receipt-01", 0),
			 0);
	fail_batch_directory_sync = true;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-retry", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 2,
				 &linked),
			 -EIO);
	ck_assert(linked); /* visible batch, durability is uncertain */
	ck_assert_int_eq(faccessat(stage_dirfd, name, F_OK, 0), 0);
	fail_batch_directory_sync = false;
	linked = true;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-final", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 2,
				 &linked),
			 0);
	ck_assert(!linked);
}
END_TEST

START_TEST(test_stage_existing_batch_conflict)
{
	struct fixture f;
	bool linked = false;

	fixture_init(&f, 1);
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-first", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 0);
	ck_assert(linked);
	f.receipts[0].status = NFS4ERR_NXIO;
	f.device_errors[0].de_status = NFS4ERR_NXIO;
	encode_return(&f, 1);
	linked = true;
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-conflict", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	assert_receipt_exists(&f.receipts[0]); /* retained orphan */
}
END_TEST

static void assert_inventory_refused_unchanged(const struct fixture *f,
					       size_t max_entries,
					       size_t capacity)
{
	char names[2][REFFS_V4_IOERR_BATCH_NAME_LEN];
	size_t count = 77;

	memset(names, 0xa5, sizeof(names));
	ck_assert_int_ne(reffs_v4_grant_return_scan_at(
				 stage_dirfd, f->batch.store_id,
				 f->batch.super_id, f->batch.file_id,
				 f->batch.inode_no, max_entries, 4096, names,
				 capacity, &count),
			 0);
	ck_assert_uint_eq(count, 77);
	for (size_t i = 0; i < sizeof(names); i++)
		ck_assert_uint_eq(((const uint8_t *)names)[i], 0xa5);
}

START_TEST(test_cold_mixed_return_inventory)
{
	struct fixture f;
	char names[2][REFFS_V4_IOERR_BATCH_NAME_LEN];
	char expected[2][REFFS_V4_IOERR_BATCH_NAME_LEN];
	char outstanding[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	bool accepted[2] = { true, true };
	char accepted_batch[REFFS_V4_IOERR_BATCH_NAME_LEN];
	size_t count = 77;
	bool linked;
	int fd;

	fixture_init(&f, 2);
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "inventory-first", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 2,
				 &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, expected[0],
						   sizeof(expected[0])),
			 0);
	f.grant.grant_serial++;
	f.batch.grant_serial++;
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "inventory-second", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 2,
				 &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, expected[1],
						   sizeof(expected[1])),
			 0);
	memcpy(accepted_batch, expected[0], sizeof(accepted_batch));
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "inventory-accept-first",
				 accepted_batch, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4096, &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_grant_return_scan_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 100, 4096, names, 2, &count),
			 0);
	ck_assert_uint_eq(count, 2);
	if (strcmp(expected[0], expected[1]) > 0) {
		char swapped[REFFS_V4_IOERR_BATCH_NAME_LEN];

		memcpy(swapped, expected[0], sizeof(swapped));
		memcpy(expected[0], expected[1], sizeof(swapped));
		memcpy(expected[1], swapped, sizeof(swapped));
	}
	ck_assert_str_eq(names[0], expected[0]);
	ck_assert_str_eq(names[1], expected[1]);
	count = 77;
	ck_assert_int_eq(reffs_v4_grant_return_scan_with_outcomes_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 100, 4096, names, accepted,
				 2, &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_int_eq(accepted[0], !strcmp(names[0], accepted_batch));
	ck_assert_int_eq(accepted[1], !strcmp(names[1], accepted_batch));
	assert_inventory_refused_unchanged(&f, 100, 1);
	assert_inventory_refused_unchanged(&f, 1, 2);

	/* An outstanding grant is valid inventory even without a return batch. */
	f.grant.grant_serial++;
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_issued_layout_name_for(
				 f.grant.file_id, f.grant.grant_serial,
				 outstanding, sizeof(outstanding)),
			 0);
	count = 77;
	ck_assert_int_eq(reffs_v4_grant_return_scan_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 100, 4096, names, 2, &count),
			 0);
	ck_assert_uint_eq(count, 2);
	ck_assert_str_eq(names[0], expected[0]);
	ck_assert_str_eq(names[1], expected[1]);
	fd = openat(stage_dirfd, outstanding,
		    O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	assert_inventory_refused_unchanged(&f, 100, 2);
}
END_TEST

START_TEST(test_cold_mixed_foreign_grant_refused)
{
	struct fixture f;
	uint8_t file_id[16];

	fixture_init(&f, 1);
	memcpy(file_id, f.grant.file_id, sizeof(file_id));
	f.grant.file_id[0] ^= 1;
	publish_grant(&f);
	memcpy(f.batch.file_id, file_id, sizeof(file_id));
	assert_inventory_refused_unchanged(&f, 100, 1);
}
END_TEST

START_TEST(test_cold_mixed_inventory_refusals)
{
	struct fixture f;
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool linked;
	int fd;

	fixture_init(&f, 1);
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "inventory-return", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 0);
	fd = openat(stage_dirfd, "inventory-unresolved",
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(close(fd), 0);
	assert_inventory_refused_unchanged(&f, 100, 2);
	ck_assert_int_eq(unlinkat(stage_dirfd, "inventory-unresolved", 0), 0);

	f.receipts[0].status = NFS4ERR_NXIO;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 stage_dirfd, "inventory-orphan",
				 &f.receipts[0], &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&f.receipts[0], name,
						     sizeof(name)),
			 0);
	assert_inventory_refused_unchanged(&f, 100, 2);
	ck_assert_int_eq(unlinkat(stage_dirfd, name, 0), 0);
	f.receipts[0].status = NFS4ERR_IO;
	ck_assert_int_eq(reffs_v4_ioerr_receipt_name(&f.receipts[0], name,
						     sizeof(name)),
			 0);
	ck_assert_int_eq(unlinkat(stage_dirfd, name, 0), 0);
	assert_inventory_refused_unchanged(&f, 100, 2);
	ck_assert_int_eq(reffs_v4_ioerr_receipt_publish_at(
				 stage_dirfd, "inventory-restore",
				 &f.receipts[0], &linked),
			 0);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, batch_name,
						   sizeof(batch_name)),
			 0);
	fd = openat(stage_dirfd, batch_name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	assert_inventory_refused_unchanged(&f, 100, 2);
}
END_TEST

START_TEST(test_return_outcome_codec_requires_exact_seal)
{
	struct reffs_v4_return_outcome input = { 0 }, output, before;
	/* Independent SHA-256 of domain including NUL plus bytes [0, 124). */
	static const uint8_t expected_seal[32] = {
		0xd4, 0x8c, 0x70, 0x00, 0x09, 0x1c, 0x63, 0x61,
		0xaf, 0x75, 0x8c, 0x5e, 0x06, 0x52, 0x9a, 0x70,
		0x29, 0x7a, 0x0b, 0x8d, 0xe4, 0xa5, 0xf9, 0x1b,
		0x6b, 0x7d, 0x3b, 0xab, 0xb4, 0x75, 0xcb, 0x8e,
	};
	uint8_t bytes[REFFS_V4_RETURN_OUTCOME_LEN];
	char name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];

	memcpy(input.batch_name, "batch-", 6);
	memset(input.batch_name + 6, 'a', 64);
	memcpy(input.batch_name + 70, ".rec", 5);
	memset(input.batch_seal, 0x33, sizeof(input.batch_seal));
	ck_assert_int_eq(reffs_v4_return_outcome_name(input.batch_name, name),
			 0);
	ck_assert_int_eq(strncmp(name, "accept-", 7), 0);
	ck_assert_int_eq(reffs_v4_return_outcome_encode(&input, bytes), 0);
	ck_assert_mem_eq(bytes, "RFACCV04", 8);
	ck_assert_mem_eq(bytes + 16, input.batch_name, 74);
	ck_assert_mem_eq(bytes + 92, input.batch_seal, 32);
	ck_assert_mem_eq(bytes + 124, expected_seal, sizeof(expected_seal));
	memset(&output, 0xa5, sizeof(output));
	ck_assert_int_eq(reffs_v4_return_outcome_decode(bytes, sizeof(bytes),
							&output),
			 0);
	ck_assert_mem_eq(&output, &input, sizeof(input));
	before = output;
	ck_assert_int_ne(reffs_v4_return_outcome_decode(
				 bytes, sizeof(bytes) - 1, &output),
			 0);
	ck_assert_mem_eq(&output, &before, sizeof(output));
	bytes[92] ^= 1;
	ck_assert_int_eq(reffs_v4_return_outcome_decode(bytes, sizeof(bytes),
							&output),
			 -EBADMSG);
	ck_assert_mem_eq(&output, &before, sizeof(output));
}
END_TEST

static void
stage_outcome_fixture(struct fixture *f, unsigned int count,
		      char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN],
		      char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN])
{
	bool linked = false;

	fixture_init(f, count);
	publish_grant(f);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-outcome-batch", &f->batch,
				 f->raw_body, f->raw_length, f->receipts, count,
				 &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(
		reffs_v4_ioerr_batch_name(&f->batch, batch_name,
					  REFFS_V4_IOERR_BATCH_NAME_LEN),
		0);
	ck_assert_int_eq(reffs_v4_return_outcome_name(batch_name, outcome_name),
			 0);
}

START_TEST(test_return_outcome_cold_inventory)
{
	struct fixture f;
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	char names[1][REFFS_V4_IOERR_BATCH_NAME_LEN];
	bool accepted[1] = { true };
	bool linked = false;
	size_t count = 77;
	int fd;

	stage_outcome_fixture(&f, 1, batch_name, outcome_name);
	ck_assert_int_eq(reffs_v4_grant_return_scan_with_outcomes_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4, 4096, names, accepted, 1,
				 &count),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_str_eq(names[0], batch_name);
	ck_assert(!accepted[0]);
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "inventory-outcome", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 0);
	ck_assert(linked);
	count = 77;
	ck_assert_int_eq(reffs_v4_grant_return_scan_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 5, 4096, names, 1, &count),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert_str_eq(names[0], batch_name);
	accepted[0] = false;
	count = 77;
	ck_assert_int_eq(reffs_v4_grant_return_scan_with_outcomes_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 5, 4096, names, accepted, 1,
				 &count),
			 0);
	ck_assert_uint_eq(count, 1);
	ck_assert(accepted[0]);
	fd = openat(stage_dirfd, outcome_name,
		    O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	memset(names, 0xa5, sizeof(names));
	accepted[0] = false;
	count = 77;
	ck_assert_int_ne(reffs_v4_grant_return_scan_with_outcomes_at(
				 stage_dirfd, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 5, 4096, names, accepted, 1,
				 &count),
			 0);
	ck_assert_uint_eq(count, 77);
	ck_assert(!accepted[0]);
	for (size_t i = 0; i < sizeof(names); i++)
		ck_assert_uint_eq(((const uint8_t *)names)[i], 0xa5);
}
END_TEST

START_TEST(test_return_outcome_cold_join_and_retry)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch recovered, before;
	struct reffs_v4_ioerr_receipt receipts[32];
	uint8_t seals[32 * 32];
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	bool linked = false;

	stage_outcome_fixture(&f, 32, batch_name, outcome_name);
	memset(&recovered, 0xa5, sizeof(recovered));
	before = recovered;
	ck_assert_int_eq(reffs_v4_return_outcome_read_at(
				 stage_dirfd, outcome_name, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4096, &recovered, seals,
				 sizeof(seals), receipts, 32),
			 -ENOENT);
	ck_assert_mem_eq(&recovered, &before, sizeof(recovered));
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "stage-outcome", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 0);
	ck_assert(linked);
	ck_assert_int_eq(reffs_v4_return_outcome_read_at(
				 stage_dirfd, outcome_name, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4096, &recovered, seals,
				 sizeof(seals), receipts, 32),
			 0);
	ck_assert_uint_eq(recovered.receipt_count, 32);
	ck_assert_mem_eq(recovered.raw_body_digest, f.batch.raw_body_digest,
			 32);
	ck_assert_mem_eq(receipts, f.receipts, sizeof(receipts));
	linked = true;
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "retry-outcome", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 0);
	ck_assert(!linked);
}
END_TEST

START_TEST(test_return_outcome_requires_batch_and_reports_uncertainty)
{
	struct fixture f;
	struct reffs_v4_ioerr_batch recovered;
	struct reffs_v4_ioerr_receipt receipt;
	uint8_t seals[32];
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	bool linked = true;
	int fd;

	fixture_init(&f, 1);
	publish_grant(&f);
	ck_assert_int_eq(reffs_v4_ioerr_batch_name(&f.batch, batch_name,
						   sizeof(batch_name)),
			 0);
	ck_assert_int_eq(reffs_v4_return_outcome_name(batch_name, outcome_name),
			 0);
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "missing-batch", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 -ENOENT);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(stage_dirfd, outcome_name, F_OK, 0), -1);
	ck_assert_int_eq(reffs_v4_grant_return_stage_at(
				 stage_dirfd, "stage-batch", &f.batch,
				 f.raw_body, f.raw_length, f.receipts, 1,
				 &linked),
			 0);
	fail_outcome_directory_sync = true;
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "uncertain-outcome", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 -EIO);
	ck_assert(linked);
	fail_outcome_directory_sync = false;
	ck_assert_int_eq(reffs_v4_return_outcome_read_at(
				 stage_dirfd, outcome_name, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4096, &recovered, seals,
				 sizeof(seals), &receipt, 1),
			 0);
	linked = true;
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "retry-uncertain", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 0);
	ck_assert(!linked);
	fd = openat(stage_dirfd, batch_name, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	ck_assert_int_ne(reffs_v4_return_outcome_read_at(
				 stage_dirfd, outcome_name, f.batch.store_id,
				 f.batch.super_id, f.batch.file_id,
				 f.batch.inode_no, 4096, &recovered, seals,
				 sizeof(seals), &receipt, 1),
			 0);
}
END_TEST

START_TEST(test_return_outcome_conflicting_final_refuses_retry)
{
	struct fixture f;
	char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN];
	char outcome_name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	bool linked = false;
	int fd;

	stage_outcome_fixture(&f, 1, batch_name, outcome_name);
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "first-outcome", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 0);
	ck_assert(linked);
	fd = openat(stage_dirfd, outcome_name,
		    O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	ck_assert_int_ge(fd, 0);
	ck_assert_int_eq(pwrite(fd, "X", 1, 0), 1);
	ck_assert_int_eq(close(fd), 0);
	linked = true;
	ck_assert_int_eq(reffs_v4_return_outcome_publish_at(
				 stage_dirfd, "conflict-outcome", batch_name,
				 f.batch.store_id, f.batch.super_id,
				 f.batch.file_id, f.batch.inode_no, 4096,
				 &linked),
			 -EBADMSG);
	ck_assert(!linked);
	ck_assert_int_eq(faccessat(stage_dirfd, "conflict-outcome", F_OK, 0),
			 -1);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("V4 FFv2 grant/return binding");
	TCase *cases = tcase_create("offline join");
	TCase *stage = tcase_create("cold custody stage");
	TCase *outcome = tcase_create("return outcome");
	SRunner *runner;
	int failed;

	tcase_add_test(cases, test_exact_one_and_two_member_returns);
	tcase_add_test(cases,
		       test_trusted_token_cursor_plan_is_monotonic_and_atomic);
	tcase_add_test(cases, test_trusted_cursor_record_exact_codec);
	tcase_add_test(cases, test_trusted_cursor_recovery_scope_and_floor);
	tcase_add_test(
		cases,
		test_trusted_issued_members_have_distinct_non_special_tokens);
	tcase_add_test(
		cases,
		test_trusted_grant_plan_extracts_exact_members_atomically);
	tcase_add_test(
		cases,
		test_trusted_grant_plan_preserves_exact_handle_and_padding);
	tcase_add_test(cases, test_select_unique_return_identity);
	tcase_add_test(cases, test_collect_raw_return_receipts_bind);
	tcase_add_test(cases, test_collect_refusals_preserve_outputs);
	tcase_add_test(cases, test_prepare_collects_and_selects_atomically);
	tcase_add_test(cases,
		       test_prepare_refuses_ambiguous_bad_body_and_capacity);
	tcase_add_test(cases,
		       test_select_refuses_missing_ambiguous_and_bad_body);
	tcase_add_test(cases, test_linux_layoutreturn_literal_body);
	tcase_add_test(cases, test_return_outcome_codec_requires_exact_seal);
	tcase_add_test(cases, test_cold_codec_records_bind);
	tcase_add_test(cases, test_identity_and_range_refusals);
	tcase_add_test(cases, test_wrong_member_and_receipt_refusals);
	tcase_add_test(cases, test_malformed_and_trailing_bodies_refuse);
	tcase_add_test(cases, test_unsupported_stats_and_body_digest_refuse);
	suite_add_tcase(suite, cases);
	tcase_add_checked_fixture(stage, stage_setup, stage_teardown);
	tcase_add_test(stage, test_stage_cold_one_two_and_exact_retry);
	tcase_add_test(stage, test_prepare_stage_cold_one_two_and_thirty_two);
	tcase_add_test(stage, test_prepare_stage_receipt_sync_retry);
	tcase_add_test(stage, test_prepare_stage_refusal_and_link_uncertainty);
	tcase_add_test(stage, test_select_from_sealed_grant_inventory);
	tcase_add_test(stage, test_stage_refuses_before_publication);
	tcase_add_test(stage,
		       test_stage_preserves_partial_files_and_sync_uncertainty);
	tcase_add_test(stage, test_stage_existing_batch_conflict);
	tcase_add_test(stage, test_cold_mixed_return_inventory);
	tcase_add_test(stage, test_cold_mixed_foreign_grant_refused);
	tcase_add_test(stage, test_cold_mixed_inventory_refusals);
	tcase_add_test(stage, test_recover_missing_and_changed_files_refuse);
	tcase_add_test(stage,
		       test_recover_wrong_member_range_and_identity_refuse);
	tcase_add_test(stage, test_recover_small_output_refuses_unchanged);
	suite_add_tcase(suite, stage);
	tcase_add_checked_fixture(outcome, stage_setup, stage_teardown);
	tcase_add_test(outcome, test_return_outcome_cold_inventory);
	tcase_add_test(outcome, test_return_outcome_cold_join_and_retry);
	tcase_add_test(
		outcome,
		test_return_outcome_requires_batch_and_reports_uncertainty);
	tcase_add_test(outcome,
		       test_return_outcome_conflicting_final_refuses_retry);
	suite_add_tcase(suite, outcome);
	runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? 1 : 0;
}
