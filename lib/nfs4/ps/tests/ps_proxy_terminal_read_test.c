/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * Offline LAYOUTGET -> EC CHUNK_READ -> proxy READ -> NFS READ result.
 * The layout XDR is decoded by production mds_layout_get. Linker wrappers
 * replace only the external device/session/CHUNK transports, so no NFS
 * service or data server is contacted.
 */

#include <check.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <urcu.h>

#include "ec_client.h"
#include "nfs4/compound.h"
#include "nfs4/ops.h"
#include "ps_inode.h"
#include "ps_sb.h"
#include "ps_state.h"
#include "reffs/inode.h"
#include "reffs/super_block.h"
#include "ffv2_status.h"
#include "chunk_result.h"

#define TEST_K 4
#define TEST_M 2
#define TEST_N (TEST_K + TEST_M)
#define TEST_LISTENER 7
#define PASSTHROUGH_K 2
#define PASSTHROUGH_BYTES (PASSTHROUGH_K * 4096)

enum layout_variant {
	LAYOUT_VALID,
	LAYOUT_WRONG_ENCODING,
	LAYOUT_WRONG_GEOMETRY,
	LAYOUT_EXTRA_STRIPE,
	LAYOUT_EXTRA_MIRROR,
	LAYOUT_REFRESH_WRONG_GEOMETRY,
	LAYOUT_REFRESH_WRONG_DEVICE,
	LAYOUT_TIGHT_TOKEN,
	LAYOUT_NONANON_LOOSE_TOKEN,
	LAYOUT_SPECIAL_TIGHT_TOKEN,
	LAYOUT_MISSING_FILE_INFO,
	LAYOUT_MULTIPLE_FILE_INFO,
	LAYOUT_MISSING_SECOND_SYNTHETIC,
	LAYOUT_PASSTHROUGH,
	LAYOUT_PASSTHROUGH_ONE_COPY,
	LAYOUT_REPLICATED,
};

static struct mds_session g_mds;
static bool g_terminal;
static enum layout_variant g_variant;
static unsigned int g_layouts;
static unsigned int g_devices;
static unsigned int g_created;
static unsigned int g_destroyed;
static unsigned int g_fail_session_mask;
static unsigned int g_fail_device_mask;
static bool g_bad_second_coupling;
static unsigned int g_reads;
static unsigned int g_returns;
static unsigned int g_errors;
static uint8_t g_passthrough_blocks[PASSTHROUGH_K][4096];
static unsigned int g_passthrough_stages[PASSTHROUGH_K];
static unsigned int g_writes;
static unsigned int g_finalizes;
static unsigned int g_commits;
static uint8_t g_mirror_blocks[PASSTHROUGH_K][2][4096];
static unsigned int g_mirror_stages[PASSTHROUGH_K][2];
static bool g_mirror_fail_read;
static bool g_mirror_terminal_read;
static bool g_refuse_pending_return;
static bool g_ds_trust_ack;

static void reset_fixture(bool terminal, enum layout_variant variant)
{
	memset(&g_mds, 0, sizeof(g_mds));
	memset(g_mds.ms_sessionid, 0xA5, sizeof(g_mds.ms_sessionid));
	g_mds.ms_slot_seqid = 1;
	/* Offline fixture: these negotiated bits stand in for the MDS
	 * EXCHANGE_ID request and response, not a live server handshake. */
	g_mds.ms_exchgid_flags = EXCHGID4_FLAG_USE_TRUST_STATEID;
	g_mds.ms_exchgid_ack_flags = EXCHGID4_FLAG_USE_TRUST_STATEID;
	g_terminal = terminal;
	g_variant = variant;
	g_layouts = g_devices = g_created = g_destroyed = 0;
	g_fail_session_mask = 0;
	g_fail_device_mask = 0;
	g_bad_second_coupling = false;
	g_reads = g_returns = g_errors = 0;
	g_writes = g_finalizes = g_commits = 0;
	memset(g_passthrough_stages, 0, sizeof(g_passthrough_stages));
	memset(g_passthrough_blocks[0], 0x3A, 4096);
	memset(g_passthrough_blocks[1], 0xC7, 4096);
	for (size_t i = 0; i < PASSTHROUGH_K; i++) {
		memset(g_mirror_blocks[i][0], 0x3A, 4096);
		memset(g_mirror_blocks[i][1], 0xC7, 4096);
	}
	memset(g_mirror_stages, 0, sizeof(g_mirror_stages));
	g_mirror_fail_read = false;
	g_mirror_terminal_read = false;
	g_refuse_pending_return = false;
	g_ds_trust_ack = true;
}

/* mds_layout_get itself remains real; supply its successful wire body. */
int mds_compound_send_with_auth(struct mds_compound *mc,
				struct mds_session *ms __attribute__((unused)),
				const struct authunix_parms *creds
				__attribute__((unused)))
{
	ck_assert_uint_eq(mc->mc_count, 3);
	if (mc->mc_args.argarray.argarray_val[2].argop == OP_LAYOUTERROR) {
		g_errors++;
		return 0;
	}
	if (mc->mc_args.argarray.argarray_val[2].argop == OP_LAYOUTRETURN) {
		g_returns++;
		return 0;
	}
	ck_assert_int_eq(mc->mc_args.argarray.argarray_val[2].argop,
			 OP_LAYOUTGET);
	enum layout_variant variant = g_variant;
	bool changed_device = variant == LAYOUT_REFRESH_WRONG_DEVICE &&
			      g_layouts != 0;
	if (variant == LAYOUT_REFRESH_WRONG_GEOMETRY)
		variant = g_layouts == 0 ? LAYOUT_VALID : LAYOUT_WRONG_GEOMETRY;
	g_layouts++;

	ffv2_layout4 layout = { 0 };
	ffv2_mirror4 mirrors[2] = { 0 };
	ffv2_mirror4 *mirror = &mirrors[0];
	ffv2_stripes4 stripes[2] = { 0 };
	ffv2_data_server4 servers[TEST_N] = { 0 };
	ffv2_file_info4 infos[TEST_N] = { 0 };
	ffv2_file_info4 extra_infos[2] = { 0 };
	char handles[TEST_N];
	char users[TEST_N][16];
	char groups[TEST_N][16];
	bool passthrough = variant == LAYOUT_PASSTHROUGH ||
			   variant == LAYOUT_PASSTHROUGH_ONE_COPY;
	bool simple = passthrough || variant == LAYOUT_REPLICATED;
	int k = variant == LAYOUT_PASSTHROUGH_ONE_COPY ? 1 :
		simple				       ? PASSTHROUGH_K :
							 TEST_K;
	int m = simple ? 0 : TEST_M;
	int n = k + m;

	layout.ffv2l_mirrors.ffv2l_mirrors_len =
		variant == LAYOUT_EXTRA_MIRROR ? 2 : 1;
	layout.ffv2l_mirrors.ffv2l_mirrors_val = mirrors;
	mirror->ffv2m_encoding_type_data.ffv2etd_encoding =
		variant == LAYOUT_WRONG_ENCODING ?
			FFV2_ENCODING_MOJETTE_SYSTEMATIC :
		passthrough		     ? FFV2_ENCODING_PASSTHROUGH :
		variant == LAYOUT_REPLICATED ? FFV2_ENCODING_REPLICATED :
					       FFV2_ENCODING_RS_VANDERMONDE;
	ffv2_data_protection4 *protection =
		passthrough ?
			&mirror->ffv2m_encoding_type_data
				 .ffv2_encoding_type_data4_u
				 .ffv2etd_passthrough_protection :
		variant == LAYOUT_REPLICATED ?
			&mirror->ffv2m_encoding_type_data
				 .ffv2_encoding_type_data4_u
				 .ffv2etd_replicated_protection :
			&mirror->ffv2m_encoding_type_data
				 .ffv2_encoding_type_data4_u.ffv2etd_protection;
	protection->ffv2dp_data =
		variant == LAYOUT_WRONG_GEOMETRY ? TEST_K - 1 : k;
	protection->ffv2dp_parity = m;
	mirror->ffv2m_striping = FFV2_STRIPING_DENSE;
	mirror->ffv2m_striping_unit_size = 4096;
	mirror->ffv2m_client_id = 42;
	mirror->ffv2m_checksum_algorithm = CHECKSUM_ALG_CRC32;
	mirror->ffv2m_stripes.ffv2m_stripes_len =
		variant == LAYOUT_EXTRA_STRIPE ? 2 : 1;
	mirror->ffv2m_stripes.ffv2m_stripes_val = stripes;
	stripes[0].ffv2s_data_servers.ffv2s_data_servers_len = n;
	stripes[0].ffv2s_data_servers.ffv2s_data_servers_val = servers;
	for (int i = 0; i < n; i++) {
		snprintf(users[i], sizeof(users[i]), "%u", 1001U + i);
		snprintf(groups[i], sizeof(groups[i]), "%u", 2001U + i);
		servers[i].ffv2ds_user.utf8string_val = users[i];
		servers[i].ffv2ds_user.utf8string_len =
			variant == LAYOUT_MISSING_SECOND_SYNTHETIC && i == 1 ?
				0 :
				strlen(users[i]);
		servers[i].ffv2ds_group.utf8string_val = groups[i];
		servers[i].ffv2ds_group.utf8string_len = strlen(groups[i]);
		servers[i].ffv2ds_deviceid[0] =
			(char)(i + 1 + (changed_device && i == 0 ? 10 : 0));
		servers[i].ffv2ds_flags = i < k ? FFV2_DS_FLAGS_ACTIVE :
						  FFV2_DS_FLAGS_PARITY;
		servers[i].ffv2ds_file_info.ffv2ds_file_info_len = 1;
		servers[i].ffv2ds_file_info.ffv2ds_file_info_val = &infos[i];
		handles[i] = (char)(i + 1);
		if (variant == LAYOUT_TIGHT_TOKEN ||
		    variant == LAYOUT_NONANON_LOOSE_TOKEN) {
			infos[i].ffv2fi_stateid.seqid = (uint32_t)(0x100 + i);
			infos[i].ffv2fi_stateid.other[0] = (char)(0x40 + i);
		}
		infos[i].ffv2fi_fh_vers.nfs_fh4_len = 1;
		infos[i].ffv2fi_fh_vers.nfs_fh4_val = &handles[i];
	}
	if (simple) {
		/* Canonical PASSTHROUGH and REPLICATED: one DS per mirror. */
		layout.ffv2l_mirrors.ffv2l_mirrors_len = k;
		if (passthrough) {
			protection->ffv2dp_data = 1;
			protection->ffv2dp_parity = k - 1;
		}
		stripes[0].ffv2s_data_servers.ffv2s_data_servers_len = 1;
		if (k > 1) {
			mirrors[1] = mirrors[0];
			mirrors[1].ffv2m_stripes.ffv2m_stripes_val =
				&stripes[1];
			stripes[1].ffv2s_data_servers.ffv2s_data_servers_len =
				1;
			stripes[1].ffv2s_data_servers.ffv2s_data_servers_val =
				&servers[1];
		}
	}
	if (variant == LAYOUT_MISSING_FILE_INFO)
		servers[0].ffv2ds_file_info.ffv2ds_file_info_len = 0;
	if (variant == LAYOUT_MULTIPLE_FILE_INFO) {
		extra_infos[0] = infos[0];
		extra_infos[1] = infos[0];
		servers[0].ffv2ds_file_info.ffv2ds_file_info_len = 2;
		servers[0].ffv2ds_file_info.ffv2ds_file_info_val = extra_infos;
	}

	u_long body_len = xdr_sizeof((xdrproc_t)xdr_ffv2_layout4, &layout);
	ck_assert(body_len > 0);
	char *body = calloc(1, body_len);
	ck_assert_ptr_nonnull(body);
	XDR xdrs;

	xdrmem_create(&xdrs, body, body_len, XDR_ENCODE);
	ck_assert(xdr_ffv2_layout4(&xdrs, &layout));
	xdr_destroy(&xdrs);

	mc->mc_res.status = NFS4_OK;
	mc->mc_res.resarray.resarray_len = 3;
	mc->mc_res.resarray.resarray_val = calloc(3, sizeof(nfs_resop4));
	ck_assert_ptr_nonnull(mc->mc_res.resarray.resarray_val);
	nfs_resop4 *op = &mc->mc_res.resarray.resarray_val[2];
	op->resop = OP_LAYOUTGET;
	LAYOUTGET4res *result = &op->nfs_resop4_u.oplayoutget;
	result->logr_status = NFS4_OK;
	LAYOUTGET4resok *ok = &result->LAYOUTGET4res_u.logr_resok4;
	ok->logr_stateid.seqid = 0xdead;
	ok->logr_layout.logr_layout_len = 1;
	ok->logr_layout.logr_layout_val = calloc(1, sizeof(layout4));
	ck_assert_ptr_nonnull(ok->logr_layout.logr_layout_val);
	layout_content4 *content =
		&ok->logr_layout.logr_layout_val[0].lo_content;
	content->loc_type = LAYOUT4_FLEX_FILES_V2;
	content->loc_body.loc_body_len = (u_int)body_len;
	content->loc_body.loc_body_val = body;
	return 0;
}

int __wrap_mds_getdeviceinfo(struct mds_session *ms __attribute__((unused)),
			     const deviceid4 deviceid,
			     layouttype4 layout_type __attribute__((unused)),
			     struct ec_device *dev)
{
	unsigned int device_index = (unsigned char)deviceid[0];

	if (device_index >= 1 && device_index <= 32 &&
	    (g_fail_device_mask & (1u << (device_index - 1))))
		return -ENETUNREACH;
	memset(dev, 0, sizeof(*dev));
	g_devices++;
	snprintf(dev->ed_host, sizeof(dev->ed_host), "127.0.0.%u",
		 (unsigned char)deviceid[0]);
	dev->ed_port = 2049;
	dev->ed_tight_coupled =
		g_variant == LAYOUT_TIGHT_TOKEN ||
		g_variant == LAYOUT_SPECIAL_TIGHT_TOKEN ||
		(g_bad_second_coupling && (unsigned char)deviceid[0] == 2);
	return 0;
}

int __wrap_mds_session_create(struct mds_session *ms,
			      const char *host __attribute__((unused)))
{
	g_created++;
	if (g_fail_session_mask & (1u << (g_created - 1)))
		return -ECONNREFUSED;
	memset(ms->ms_sessionid, 0xB6, sizeof(ms->ms_sessionid));
	ms->ms_slot_seqid = 1;
	if (g_variant != LAYOUT_PASSTHROUGH &&
	    g_variant != LAYOUT_PASSTHROUGH_ONE_COPY) {
		const uint32_t required = EXCHGID4_FLAG_USE_PNFS_DS |
					  EXCHGID4_FLAG_USE_TRUST_STATEID;

		ck_assert_uint_eq(ms->ms_exchgid_flags & required, required);
		ms->ms_exchgid_ack_flags =
			g_ds_trust_ack ? required : EXCHGID4_FLAG_USE_PNFS_DS;
	}
	return 0;
}

int __wrap_mds_file_open(struct mds_session *ms __attribute__((unused)),
			 const char *path, struct mds_file *mf,
			 const struct authunix_parms *creds
			 __attribute__((unused)))
{
	static char fh = 0x5A;

	ck_assert_str_eq(path, "synthetic-passthrough");
	memset(mf, 0, sizeof(*mf));
	mf->mf_fh.nfs_fh4_val = &fh;
	mf->mf_fh.nfs_fh4_len = 1;
	return 0;
}

int __wrap_mds_file_close(struct mds_session *ms __attribute__((unused)),
			  struct mds_file *mf __attribute__((unused)))
{
	return 0;
}

void __wrap_mds_session_destroy(struct mds_session *ms __attribute__((unused)))
{
	g_destroyed++;
}

static unsigned int ds_index(const struct mds_session *ds)
{
	unsigned int index;
	const char *tag = strstr(ds->ms_owner, ":ds");

	ck_assert_ptr_nonnull(tag);
	ck_assert_int_eq(sscanf(tag + 1, "ds%u-", &index), 1);
	ck_assert_uint_lt(index,
			  g_variant == LAYOUT_PASSTHROUGH ||
					  g_variant == LAYOUT_REPLICATED ?
				  PASSTHROUGH_K :
				  TEST_N);
	return index;
}

static void assert_chunk_auth(unsigned int index,
			      const struct authunix_parms *creds)
{
	if (g_variant == LAYOUT_TIGHT_TOKEN) {
		ck_assert_ptr_null(creds);
		return;
	}
	ck_assert_ptr_nonnull(creds);
	ck_assert_str_eq(creds->aup_machname, "ffv2");
	ck_assert_uint_eq(creds->aup_uid, 1001 + index);
	ck_assert_uint_eq(creds->aup_gid, 2001 + index);
}

int __wrap_ds_chunk_write_observed(
	struct mds_session *ds, const uint8_t *fh __attribute__((unused)),
	uint32_t fh_len __attribute__((unused)), uint64_t block_offset,
	uint32_t chunk_size, const uint8_t *data, uint32_t data_len,
	uint64_t cohort_id __attribute__((unused)),
	uint32_t owner_id __attribute__((unused)), uint32_t layout_client_id,
	uint32_t checksum_algorithm __attribute__((unused)),
	const stateid4 *stateid, const chunk_guard4 *guard,
	const struct authunix_parms *creds,
	struct ps_chunk_write_observation *observation)
{
	unsigned int index = ds_index(ds);

	ck_assert(g_variant == LAYOUT_PASSTHROUGH ||
		  g_variant == LAYOUT_REPLICATED ||
		  g_variant == LAYOUT_TIGHT_TOKEN);
	ck_assert(block_offset < (g_variant == LAYOUT_REPLICATED ? 2 : 1));
	ck_assert_uint_eq(chunk_size, 4096);
	ck_assert_uint_eq(data_len, 4096);
	ck_assert_uint_eq(layout_client_id, 42);
	ck_assert_ptr_nonnull(observation);
	memset(observation, 0, sizeof(*observation));
	observation->valid = true;
	observation->requested_count = 1;
	observation->accepted_count = 1;
	observation->accepted_indices[0] = 0;
	observation->committed = FILE_SYNC4;
	assert_chunk_auth(index, creds);
	if (g_variant == LAYOUT_TIGHT_TOKEN) {
		ck_assert_ptr_nonnull(stateid);
		ck_assert_uint_eq(stateid->seqid, 0x100 + index);
		ck_assert_uint_eq((uint8_t)stateid->other[0], 0x40 + index);
		g_writes++;
		return 0;
	}
	if (g_variant == LAYOUT_REPLICATED) {
		if (g_reads) {
			ck_assert_ptr_nonnull(guard);
			/* Each copy's RMW guard must come from its own read. */
			ck_assert_uint_eq(guard->cg_gen_id, 7 + index);
			ck_assert_uint_eq(guard->cg_client_id, 42 + index);
		}
		ck_assert_uint_eq(g_mirror_stages[index][block_offset], 0);
		memcpy(g_mirror_blocks[index][block_offset], data, data_len);
		g_mirror_stages[index][block_offset] = 1;
	} else {
		ck_assert_uint_eq(g_passthrough_stages[index], 0);
		memcpy(g_passthrough_blocks[index], data, data_len);
		g_passthrough_stages[index] = 1;
	}
	g_writes++;
	return 0;
}

int __wrap_ds_chunk_finalize(
	struct mds_session *ds, const uint8_t *fh __attribute__((unused)),
	uint32_t fh_len __attribute__((unused)), uint64_t block_offset,
	uint32_t count, uint64_t cohort_id __attribute__((unused)),
	uint32_t layout_client_id, uint32_t owner_id __attribute__((unused)),
	const stateid4 *stateid, const struct authunix_parms *creds)
{
	unsigned int index = ds_index(ds);

	ck_assert(g_variant == LAYOUT_PASSTHROUGH ||
		  g_variant == LAYOUT_REPLICATED ||
		  g_variant == LAYOUT_TIGHT_TOKEN);
	ck_assert(block_offset < (g_variant == LAYOUT_REPLICATED ? 2 : 1));
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(layout_client_id, 42);
	assert_chunk_auth(index, creds);
	ck_assert_ptr_nonnull(stateid);
	if (g_variant == LAYOUT_TIGHT_TOKEN) {
		ck_assert_uint_eq(stateid->seqid, 0x100 + index);
		ck_assert_uint_eq((uint8_t)stateid->other[0], 0x40 + index);
		ck_assert_uint_eq(g_writes, TEST_N);
		g_finalizes++;
		return 0;
	}
	if (g_variant == LAYOUT_REPLICATED) {
		ck_assert_uint_ge(g_mirror_stages[0][block_offset], 1);
		ck_assert_uint_ge(g_mirror_stages[1][block_offset], 1);
		ck_assert_uint_eq(g_mirror_stages[index][block_offset], 1);
		g_mirror_stages[index][block_offset] = 2;
	} else {
		ck_assert_uint_eq(g_writes, PASSTHROUGH_K);
		ck_assert_uint_eq(g_passthrough_stages[index], 1);
		g_passthrough_stages[index] = 2;
	}
	g_finalizes++;
	return 0;
}

int __wrap_ds_chunk_commit(struct mds_session *ds,
			   const uint8_t *fh __attribute__((unused)),
			   uint32_t fh_len __attribute__((unused)),
			   uint64_t block_offset, uint32_t count,
			   uint64_t cohort_id __attribute__((unused)),
			   uint32_t layout_client_id,
			   uint32_t owner_id __attribute__((unused)),
			   const stateid4 *stateid, uint8_t writeverf_out[8],
			   const struct authunix_parms *creds)
{
	unsigned int index = ds_index(ds);

	ck_assert(g_variant == LAYOUT_PASSTHROUGH ||
		  g_variant == LAYOUT_REPLICATED ||
		  g_variant == LAYOUT_TIGHT_TOKEN);
	ck_assert(block_offset < (g_variant == LAYOUT_REPLICATED ? 2 : 1));
	ck_assert_uint_eq(count, 1);
	ck_assert_uint_eq(layout_client_id, 42);
	assert_chunk_auth(index, creds);
	ck_assert_ptr_nonnull(stateid);
	if (g_variant == LAYOUT_TIGHT_TOKEN) {
		ck_assert_uint_eq(stateid->seqid, 0x100 + index);
		ck_assert_uint_eq((uint8_t)stateid->other[0], 0x40 + index);
		ck_assert_uint_eq(g_finalizes, TEST_N);
		if (writeverf_out)
			memset(writeverf_out, 0xD4, 8);
		g_commits++;
		return 0;
	}
	if (g_variant == LAYOUT_REPLICATED) {
		ck_assert_uint_ge(g_mirror_stages[0][block_offset], 2);
		ck_assert_uint_ge(g_mirror_stages[1][block_offset], 2);
		ck_assert_uint_eq(g_mirror_stages[index][block_offset], 2);
		g_mirror_stages[index][block_offset] = 3;
	} else {
		ck_assert_uint_eq(g_finalizes, PASSTHROUGH_K);
		ck_assert_uint_eq(g_passthrough_stages[index], 2);
		g_passthrough_stages[index] = 3;
	}
	if (writeverf_out)
		memset(writeverf_out, 0xD4, 8);
	g_commits++;
	return 0;
}

int __wrap_ds_chunk_read(struct mds_session *ds,
			 const uint8_t *fh __attribute__((unused)),
			 uint32_t fh_len __attribute__((unused)),
			 uint64_t block_offset, uint32_t count,
			 uint8_t *out_data, uint32_t chunk_size,
			 uint32_t checksum_algorithm __attribute__((unused)),
			 uint32_t expected_bytes, uint32_t *nread,
			 const stateid4 *stateid, chunk_owner4 *out_owners,
			 chunk_guard4 *out_guards,
			 const struct authunix_parms *creds)
{
	unsigned int index = ds_index(ds);
	assert_chunk_auth(index, creds);
	ck_assert_uint_eq(expected_bytes, 4096);
	if (g_variant == LAYOUT_TIGHT_TOKEN) {
		ck_assert_ptr_nonnull(stateid);
		ck_assert_uint_eq(stateid->seqid, 0x100 + index);
		ck_assert_uint_eq((unsigned char)stateid->other[0],
				  0x40 + index);
		ck_assert_uint_ne(stateid->seqid, 0xdead);
	}
	g_reads++;
	*nread = 0;
	if (g_variant == LAYOUT_PASSTHROUGH) {
		ck_assert_uint_eq(count, 1);
		if (g_writes)
			ck_assert_uint_eq(g_passthrough_stages[index], 3);
		memcpy(out_data, g_passthrough_blocks[index], chunk_size);
		*nread = count;
		return 0;
	}
	if (g_variant == LAYOUT_REPLICATED) {
		ck_assert_uint_eq(count, 1);
		ck_assert(block_offset < 2);
		if (g_mirror_terminal_read && index == 0)
			return FFV2_ERR_PAYLOAD_LOST;
		if (g_mirror_fail_read && index == 1)
			return -EIO;
		memcpy(out_data, g_mirror_blocks[index][block_offset],
		       chunk_size);
		if (out_owners) {
			out_owners->co_client_id = 42;
			out_owners->co_id = (uint32_t)block_offset;
		}
		if (out_guards) {
			out_guards->cg_gen_id = 7 + index;
			out_guards->cg_client_id = 42 + index;
		}
		*nread = count;
		return 0;
	}
	if ((g_variant == LAYOUT_REFRESH_WRONG_GEOMETRY ||
	     g_variant == LAYOUT_REFRESH_WRONG_DEVICE) &&
	    index < 3)
		return -ESTALE;
	if (index == 0)
		return g_terminal ? FFV2_ERR_PAYLOAD_LOST : -EIO;
	memset(out_data, 0, (size_t)count * chunk_size);
	*nread = count;
	return 0;
}

int __wrap_mds_layout_return(struct mds_session *ms __attribute__((unused)),
			     struct mds_file *mf __attribute__((unused)),
			     const struct authunix_parms *creds
			     __attribute__((unused)),
			     struct ec_layout *layout)
{
	g_returns++;
	if (g_refuse_pending_return && layout->el_io_error_pending)
		return -EOPNOTSUPP;
	return 0;
}

static nfsstat4 run_proxy_nfs_read(bool terminal, enum layout_variant variant,
				   uint32_t *data_len)
{
	reset_fixture(terminal, variant);
	rcu_register_thread();
	ps_state_init();
	struct reffs_proxy_mds_config cfg = { 0 };
	cfg.id = TEST_LISTENER;
	cfg.port = 4098;
	cfg.mds_port = 2049;
	cfg.mds_probe = 20490;
	strncpy(cfg.address, "10.0.0.1", sizeof(cfg.address) - 1);
	ck_assert_int_eq(ps_state_register(&cfg), 0);
	ck_assert_int_eq(ps_state_set_session(TEST_LISTENER, &g_mds), 0);
	struct ps_sb_binding binding = {
		.psb_listener_id = TEST_LISTENER,
		.psb_mds_fh_len = 1,
		.psb_mds_fh = { 0xCC },
	};
	struct super_block sb = { .sb_proxy_binding = &binding };
	struct inode inode = { .i_mode = S_IFREG | 0644, .i_sb = &sb };
	sb.sb_root_inode = &inode;
	struct compound compound = { 0 };
	COMPOUND4args args = { 0 };
	COMPOUND4res res = { 0 };
	nfs_argop4 argop = { .argop = OP_READ };
	nfs_resop4 resop = { .resop = OP_READ };

	argop.nfs_argop4_u.opread.count = 4096;
	args.argarray.argarray_len = 1;
	args.argarray.argarray_val = &argop;
	res.resarray.resarray_len = 1;
	res.resarray.resarray_val = &resop;
	compound.c_args = &args;
	compound.c_res = &res;
	compound.c_inode = &inode;
	compound.c_curr_nfh.nfh_ino = 1;
	ck_assert_uint_eq(nfs4_op_read(&compound), 0);
	READ4res *read = &resop.nfs_resop4_u.opread;
	nfsstat4 status = read->status;
	*data_len = status == NFS4_OK ? read->READ4res_u.resok4.data.data_len :
					0;
	if (status == NFS4_OK)
		free(read->READ4res_u.resok4.data.data_val);
	else {
		ck_assert_uint_eq(read->READ4res_u.resok4.data.data_len, 0);
		ck_assert_ptr_null(read->READ4res_u.resok4.data.data_val);
	}
	bool refresh = variant == LAYOUT_REFRESH_WRONG_GEOMETRY ||
		       variant == LAYOUT_REFRESH_WRONG_DEVICE;
	bool bad_token = variant == LAYOUT_NONANON_LOOSE_TOKEN ||
			 variant == LAYOUT_SPECIAL_TIGHT_TOKEN;
	bool resolved = variant == LAYOUT_VALID ||
			variant == LAYOUT_TIGHT_TOKEN || refresh;
	ck_assert_uint_eq(g_layouts, refresh ? 2 : 1);
	ck_assert_uint_eq(g_devices, bad_token ? 1 : (resolved ? TEST_N : 0));
	ck_assert_uint_eq(g_created, resolved ? TEST_N : 0);
	ck_assert_uint_eq(g_destroyed, resolved ? TEST_N : 0);
	ck_assert_uint_eq(g_returns, refresh ? 2 : 1);
	if (refresh) {
		ck_assert_uint_eq(g_reads, 18);
		ck_assert_uint_ge(g_errors, 3);
	} else {
		ck_assert_uint_eq(g_reads,
				  resolved ? (terminal ? 1 : TEST_N) : 0);
		ck_assert_uint_eq(g_errors, resolved && !terminal ? 1 : 0);
	}
	ck_assert_int_eq(ps_state_set_session(TEST_LISTENER, NULL), 0);
	ps_state_fini();
	rcu_unregister_thread();
	return status;
}

START_TEST(test_terminal_shard_reaches_nfs_read_result)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(true, LAYOUT_VALID, &data_len),
			 NFS4ERR_PAYLOAD_LOST);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_ordinary_shard_failure_remains_reconstructable)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_VALID, &data_len),
			 NFS4_OK);
	ck_assert_uint_eq(data_len, 4096);
}
END_TEST

START_TEST(test_passthrough_range_read_refuses_chunk_path)
{
	uint8_t data[PASSTHROUGH_BYTES] = { 0 };

	reset_fixture(false, LAYOUT_PASSTHROUGH);
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						data, sizeof(data), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_STRIPE,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(g_layouts, 1);
	ck_assert_uint_eq(g_devices, 0);
	ck_assert_uint_eq(g_created, 0);
	ck_assert_uint_eq(g_destroyed, 0);
	ck_assert_uint_eq(g_reads, 0);
	ck_assert_uint_eq(g_writes, 0);
	ck_assert_uint_eq(g_finalizes, 0);
	ck_assert_uint_eq(g_commits, 0);
	ck_assert_uint_eq(g_returns, 1);
	ck_assert_uint_eq(g_errors, 0);
}
END_TEST

START_TEST(test_passthrough_one_copy_refuses_chunk_path)
{
	uint8_t data[4096] = { 0 };

	reset_fixture(false, LAYOUT_PASSTHROUGH_ONE_COPY);
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						data, sizeof(data), 0, 1, 0,
						EC_ENCODING_STRIPE,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(g_layouts, 1);
	ck_assert_uint_eq(g_devices, 0);
	ck_assert_uint_eq(g_created, 0);
	ck_assert_uint_eq(g_reads, 0);
	ck_assert_uint_eq(g_returns, 1);
}
END_TEST

START_TEST(test_passthrough_range_write_refuses_chunk_path)
{
	uint8_t input[PASSTHROUGH_BYTES];

	memset(input, 0x27, 4096);
	memset(input + 4096, 0xE1, 4096);
	reset_fixture(false, LAYOUT_PASSTHROUGH);
	ck_assert_int_eq(
		ec_write_encoding_range(&g_mds, "synthetic-passthrough", input,
					sizeof(input), 0, PASSTHROUGH_K, 0,
					EC_ENCODING_STRIPE,
					LAYOUT4_FLEX_FILES_V2, 4096),
		-EOPNOTSUPP);
	ck_assert_uint_eq(g_layouts, 1);
	ck_assert_uint_eq(g_devices, 0);
	ck_assert_uint_eq(g_created, 0);
	ck_assert_uint_eq(g_destroyed, 0);
	ck_assert_uint_eq(g_reads, 0);
	ck_assert_uint_eq(g_writes, 0);
	ck_assert_uint_eq(g_finalizes, 0);
	ck_assert_uint_eq(g_commits, 0);
	ck_assert_uint_eq(g_returns, 1);
	ck_assert_uint_eq(g_errors, 0);
}
END_TEST

START_TEST(test_replicated_range_uses_same_offset_copies)
{
	uint8_t input[8192];
	uint8_t output[8192] = { 0 };

	memset(input, 0x27, 4096);
	memset(input + 4096, 0xE1, 4096);
	reset_fixture(false, LAYOUT_REPLICATED);
	ck_assert_int_eq(
		ec_write_encoding_range(&g_mds, "synthetic-passthrough", input,
					sizeof(input), 0, PASSTHROUGH_K, 0,
					EC_ENCODING_REPLICATED,
					LAYOUT4_FLEX_FILES_V2, 4096),
		0);
	ck_assert_uint_eq(g_writes, 4);
	ck_assert_uint_eq(g_finalizes, 4);
	ck_assert_uint_eq(g_commits, 4);
	for (size_t ds = 0; ds < PASSTHROUGH_K; ds++)
		for (size_t block = 0; block < 2; block++) {
			ck_assert_uint_eq(g_mirror_stages[ds][block], 3);
			ck_assert_int_eq(memcmp(g_mirror_blocks[ds][block],
						input + block * 4096, 4096),
					 0);
		}
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 0);
	ck_assert_int_eq(memcmp(output, input, sizeof(output)), 0);
	ck_assert_uint_eq(g_layouts, 2);
	ck_assert_uint_eq(g_devices, 2 * PASSTHROUGH_K);
	ck_assert_uint_eq(g_created, 2 * PASSTHROUGH_K);
	ck_assert_uint_eq(g_destroyed, 2 * PASSTHROUGH_K);
	ck_assert_uint_eq(g_reads, 4);
	ck_assert_uint_eq(g_returns, 2);
	ck_assert_uint_eq(g_errors, 0);
}
END_TEST

START_TEST(test_replicated_partial_range_updates_both_copies)
{
	uint8_t patch[8] = { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17 };
	uint8_t output[16] = { 0 };

	reset_fixture(false, LAYOUT_REPLICATED);
	ck_assert_int_eq(
		ec_write_encoding_range(&g_mds, "synthetic-passthrough", patch,
					sizeof(patch), 4092, PASSTHROUGH_K, 0,
					EC_ENCODING_REPLICATED,
					LAYOUT4_FLEX_FILES_V2, 4096),
		0);
	ck_assert_uint_eq(g_reads, 4);
	ck_assert_uint_eq(g_writes, 4);
	ck_assert_uint_eq(g_finalizes, 4);
	ck_assert_uint_eq(g_commits, 4);
	for (size_t ds = 0; ds < PASSTHROUGH_K; ds++) {
		ck_assert_uint_eq(g_mirror_stages[ds][0], 3);
		ck_assert_uint_eq(g_mirror_stages[ds][1], 3);
		ck_assert_int_eq(
			memcmp(g_mirror_blocks[ds][0] + 4092, patch, 4), 0);
		ck_assert_int_eq(memcmp(g_mirror_blocks[ds][1], patch + 4, 4),
				 0);
		ck_assert_uint_eq(g_mirror_blocks[ds][0][4091], 0x3A);
		ck_assert_uint_eq(g_mirror_blocks[ds][1][4], 0xC7);
	}
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 4088,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 0);
	ck_assert_uint_eq(output[0], 0x3A);
	ck_assert_int_eq(memcmp(output + 4, patch, sizeof(patch)), 0);
	ck_assert_uint_eq(output[12], 0xC7);
}
END_TEST

START_TEST(test_replicated_partial_write_refuses_missing_guard)
{
	uint8_t patch = 0x21;

	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_fail_read = true;
	ck_assert_int_eq(ec_write_encoding_range(
				 &g_mds, "synthetic-passthrough", &patch, 1, 0,
				 PASSTHROUGH_K, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, 4096),
			 -EIO);
	ck_assert_uint_eq(g_writes, 0);
	ck_assert_uint_eq(g_finalizes, 0);
	ck_assert_uint_eq(g_commits, 0);
	ck_assert_uint_eq(g_mirror_blocks[0][0][0], 0x3A);
	ck_assert_uint_eq(g_mirror_blocks[1][0][0], 0x3A);
}
END_TEST

START_TEST(test_replicated_partial_write_refuses_divergent_replicas)
{
	uint8_t patch = 0x21;

	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_blocks[1][0][0] = 0xB4;
	ck_assert_int_eq(ec_write_encoding_range(
				 &g_mds, "synthetic-passthrough", &patch, 1, 1,
				 PASSTHROUGH_K, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, 4096),
			 -EIO);
	ck_assert_uint_eq(g_reads, PASSTHROUGH_K);
	ck_assert_uint_eq(g_writes, 0);
	ck_assert_uint_eq(g_finalizes, 0);
	ck_assert_uint_eq(g_commits, 0);
	ck_assert_uint_eq(g_mirror_blocks[0][0][0], 0x3A);
	ck_assert_uint_eq(g_mirror_blocks[1][0][0], 0xB4);
	ck_assert_uint_eq(g_mirror_blocks[0][0][1], 0x3A);
	ck_assert_uint_eq(g_mirror_blocks[1][0][1], 0x3A);
}
END_TEST

START_TEST(test_replicated_read_tolerates_missing_replica)
{
	uint8_t output[4096] = { 0 };

	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_fail_read = true;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 0);
	uint8_t expected[sizeof(output)];
	memset(expected, 0x3A, sizeof(expected));
	ck_assert_int_eq(memcmp(output, expected, sizeof(output)), 0);
	ck_assert_uint_eq(g_reads, PASSTHROUGH_K);
	ck_assert_uint_ge(g_errors, 1);
}
END_TEST

START_TEST(test_replicated_range_read_refuses_lost_error_custody)
{
	uint8_t output[4096] = { 0 };

	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_fail_read = true;
	g_refuse_pending_return = true;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(g_reads, PASSTHROUGH_K);
	ck_assert_uint_ge(g_errors, 1);
	ck_assert_uint_eq(g_returns, 1);
}
END_TEST

START_TEST(test_replicated_whole_read_refuses_lost_error_custody)
{
	struct mds_file mf = { 0 };
	char fh = 0x5A;
	uint8_t output[4096] = { 0 };
	size_t out_len = 77;

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_fail_read = true;
	g_refuse_pending_return = true;
	ck_assert_int_eq(ec_read_encoding_with_file(
				 &g_mds, &mf, output, sizeof(output), &out_len,
				 PASSTHROUGH_K, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, 0, 4096, NULL, NULL),
			 -EOPNOTSUPP);
	ck_assert_uint_eq(out_len, 0);
	ck_assert_uint_eq(g_reads, PASSTHROUGH_K);
	ck_assert_uint_ge(g_errors, 1);
	ck_assert_uint_eq(g_returns, 1);
}
END_TEST

START_TEST(test_replicated_read_preserves_terminal_loss)
{
	uint8_t output[4096];
	uint8_t unchanged[sizeof(output)];

	memset(output, 0xA5, sizeof(output));
	memcpy(unchanged, output, sizeof(output));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_terminal_read = true;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 FFV2_ERR_PAYLOAD_LOST);
	ck_assert_int_eq(memcmp(output, unchanged, sizeof(output)), 0);
	ck_assert_uint_eq(g_created, PASSTHROUGH_K);
	ck_assert_uint_eq(g_reads, 1);
	ck_assert_uint_eq(g_writes, 0);
}
END_TEST

START_TEST(test_replicated_read_tolerates_unconnected_copy)
{
	uint8_t output[4096] = { 0 };
	uint8_t expected[sizeof(output)];

	memset(expected, 0x3A, sizeof(expected));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_fail_session_mask = 1u; /* first copy cannot establish a session */
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 0);
	ck_assert_int_eq(memcmp(output, expected, sizeof(output)), 0);
	ck_assert_uint_eq(g_created, PASSTHROUGH_K);
	ck_assert_uint_eq(g_destroyed, 1);
	ck_assert_uint_eq(g_reads, 1);
	ck_assert_uint_ge(g_errors, 1);
}
END_TEST

START_TEST(test_replicated_read_refuses_no_connected_copy)
{
	uint8_t output[4096];
	uint8_t unchanged[sizeof(output)];

	memset(output, 0xA5, sizeof(output));
	memcpy(unchanged, output, sizeof(output));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_fail_session_mask = (1u << PASSTHROUGH_K) - 1;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -ECONNREFUSED);
	ck_assert_int_eq(memcmp(output, unchanged, sizeof(output)), 0);
	ck_assert_uint_eq(g_created, PASSTHROUGH_K);
	ck_assert_uint_eq(g_destroyed, 0);
	ck_assert_uint_eq(g_reads, 0);
}
END_TEST

START_TEST(test_replicated_read_refuses_invalid_copy_authority)
{
	uint8_t output[4096];
	uint8_t unchanged[sizeof(output)];

	memset(output, 0xA5, sizeof(output));
	memcpy(unchanged, output, sizeof(output));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_bad_second_coupling = true;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EINVAL);
	ck_assert_int_eq(memcmp(output, unchanged, sizeof(output)), 0);
	ck_assert_uint_eq(g_devices, PASSTHROUGH_K);
	ck_assert_uint_eq(g_created, 1);
	ck_assert_uint_eq(g_destroyed, 1);
	ck_assert_uint_eq(g_reads, 0);
}
END_TEST

START_TEST(test_replicated_whole_read_tolerates_unresolved_copy)
{
	struct mds_file mf = { 0 };
	char fh = 0x5A;
	uint8_t output[4096] = { 0 };
	uint8_t expected[sizeof(output)];
	size_t out_len = 77;

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	memset(expected, 0x3A, sizeof(expected));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_fail_device_mask = 1u;
	ck_assert_int_eq(ec_read_encoding_with_file(
				 &g_mds, &mf, output, sizeof(output), &out_len,
				 PASSTHROUGH_K, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, 0, 4096, NULL, NULL),
			 0);
	ck_assert_uint_eq(out_len, sizeof(output));
	ck_assert_int_eq(memcmp(output, expected, sizeof(output)), 0);
	ck_assert_uint_eq(g_created, 1);
	ck_assert_uint_eq(g_destroyed, 1);
	ck_assert_uint_eq(g_reads, 1);
	ck_assert_uint_ge(g_errors, 1);
}
END_TEST

START_TEST(test_replicated_partial_write_refuses_unconnected_copy)
{
	uint8_t patch = 0x21;

	reset_fixture(false, LAYOUT_REPLICATED);
	g_fail_session_mask = 1u;
	ck_assert_int_eq(ec_write_encoding_range(
				 &g_mds, "synthetic-passthrough", &patch, 1, 0,
				 PASSTHROUGH_K, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, 4096),
			 -ECONNREFUSED);
	ck_assert_uint_eq(g_reads, 0);
	ck_assert_uint_eq(g_writes, 0);
	ck_assert_uint_eq(g_finalizes, 0);
	ck_assert_uint_eq(g_commits, 0);
	ck_assert_uint_eq(g_mirror_blocks[0][0][0], 0x3A);
	ck_assert_uint_eq(g_mirror_blocks[1][0][0], 0x3A);
}
END_TEST

START_TEST(test_replicated_range_read_refuses_divergent_copies)
{
	uint8_t output[4096];
	uint8_t unchanged[sizeof(output)];

	memset(output, 0xA5, sizeof(output));
	memcpy(unchanged, output, sizeof(output));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_blocks[1][0][0] = 0xB4;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						PASSTHROUGH_K, 0,
						EC_ENCODING_REPLICATED,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EIO);
	ck_assert_int_eq(memcmp(output, unchanged, sizeof(output)), 0);
	ck_assert_uint_eq(g_reads, PASSTHROUGH_K);
	ck_assert_uint_eq(g_writes, 0);
}
END_TEST

START_TEST(test_replicated_whole_read_refuses_divergent_copies)
{
	struct mds_file mf = { 0 };
	char fh = 0x5A;
	uint8_t output[4096];
	uint8_t unchanged[sizeof(output)];
	size_t out_len = 77;

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	memset(output, 0xA5, sizeof(output));
	memcpy(unchanged, output, sizeof(output));
	reset_fixture(false, LAYOUT_REPLICATED);
	g_mirror_blocks[1][0][0] = 0xB4;
	ck_assert_int_eq(ec_read_encoding_with_file(
				 &g_mds, &mf, output, sizeof(output), &out_len,
				 PASSTHROUGH_K, 0, EC_ENCODING_REPLICATED,
				 LAYOUT4_FLEX_FILES_V2, 0, 4096, NULL, NULL),
			 -EIO);
	ck_assert_uint_eq(out_len, 77);
	ck_assert_int_eq(memcmp(output, unchanged, sizeof(output)), 0);
	ck_assert_uint_eq(g_reads, PASSTHROUGH_K);
	ck_assert_uint_eq(g_writes, 0);
}
END_TEST

#if SIZE_MAX > UINT32_MAX
START_TEST(test_whole_file_read_offset_refuses_before_ds_io)
{
	struct mds_file mf = { 0 };
	char fh = 0x5A;
	uint8_t byte = 0;
	size_t out_len = 77;

	mf.mf_fh.nfs_fh4_val = &fh;
	mf.mf_fh.nfs_fh4_len = 1;
	reset_fixture(false, LAYOUT_VALID);
	ck_assert_int_eq(ec_read_encoding_with_file(
				 &g_mds, &mf, &byte, SIZE_MAX, &out_len, TEST_K,
				 TEST_M, EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2,
				 0, 64, NULL, NULL),
			 -EOVERFLOW);
	ck_assert(out_len == 77);
	ck_assert_uint_eq(g_layouts, 1);
	ck_assert_uint_eq(g_devices, TEST_N);
	ck_assert_uint_eq(g_created, TEST_N);
	ck_assert_uint_eq(g_destroyed, TEST_N);
	ck_assert_uint_eq(g_reads, 0);
	ck_assert_uint_eq(g_returns, 1);
}
END_TEST
#endif

START_TEST(test_wrong_encoding_refused_before_device_resolution)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_WRONG_ENCODING,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_wrong_geometry_refused_before_device_resolution)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_WRONG_GEOMETRY,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_extra_stripe_refused_before_device_resolution)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_EXTRA_STRIPE,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_extra_mirror_refused_before_device_resolution)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_EXTRA_MIRROR,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_refresh_geometry_change_refuses_reused_sessions)
{
	uint32_t data_len;
	nfsstat4 status = run_proxy_nfs_read(
		false, LAYOUT_REFRESH_WRONG_GEOMETRY, &data_len);
	ck_assert_int_ne(status, NFS4_OK);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_refresh_device_change_refuses_reused_sessions)
{
	uint32_t data_len;
	nfsstat4 status = run_proxy_nfs_read(false, LAYOUT_REFRESH_WRONG_DEVICE,
					     &data_len);
	ck_assert_int_ne(status, NFS4_OK);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_tight_chunk_read_uses_paired_data_token)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_TIGHT_TOKEN,
					    &data_len),
			 NFS4_OK);
	ck_assert_uint_eq(data_len, 4096);
}
END_TEST

START_TEST(test_chunk_read_refuses_missing_mds_trust_ack)
{
	uint8_t output[4096] = { 0 };

	reset_fixture(false, LAYOUT_VALID);
	g_mds.ms_exchgid_ack_flags = 0;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						TEST_K, TEST_M, EC_ENCODING_RS,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EACCES);
	ck_assert_uint_eq(g_devices, 0);
	ck_assert_uint_eq(g_created, 0);
	ck_assert_uint_eq(g_reads, 0);
}
END_TEST

START_TEST(test_chunk_read_refuses_missing_ds_trust_ack)
{
	uint8_t output[4096] = { 0 };

	reset_fixture(false, LAYOUT_VALID);
	g_ds_trust_ack = false;
	ck_assert_int_eq(ec_read_encoding_range(&g_mds, "synthetic-passthrough",
						output, sizeof(output), 0,
						TEST_K, TEST_M, EC_ENCODING_RS,
						LAYOUT4_FLEX_FILES_V2, 4096),
			 -EACCES);
	ck_assert_uint_eq(g_devices, 1);
	ck_assert_uint_eq(g_created, 1);
	ck_assert_uint_eq(g_destroyed, 1);
	ck_assert_uint_eq(g_reads, 0);
}
END_TEST

START_TEST(test_tight_chunk_write_lifecycle_uses_paired_data_token)
{
	uint8_t input[TEST_K * 4096];

	memset(input, 0x5A, sizeof(input));
	reset_fixture(false, LAYOUT_TIGHT_TOKEN);
	ck_assert_int_eq(ec_write_encoding_range(
				 &g_mds, "synthetic-passthrough", input,
				 sizeof(input), 0, TEST_K, TEST_M,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 4096),
			 0);
	ck_assert_uint_eq(g_writes, TEST_N);
	ck_assert_uint_eq(g_finalizes, TEST_N);
	ck_assert_uint_eq(g_commits, TEST_N);
	ck_assert_uint_eq(g_layouts, 1);
	ck_assert_uint_eq(g_devices, TEST_N);
	ck_assert_uint_eq(g_created, TEST_N);
	ck_assert_uint_eq(g_destroyed, TEST_N);
	ck_assert_uint_eq(g_returns, 1);
}
END_TEST

START_TEST(test_loose_chunk_write_preflights_all_mirror_credentials)
{
	uint8_t input[TEST_K * 4096];

	memset(input, 0x5A, sizeof(input));
	reset_fixture(false, LAYOUT_MISSING_SECOND_SYNTHETIC);
	ck_assert_int_eq(ec_write_encoding_range(
				 &g_mds, "synthetic-passthrough", input,
				 sizeof(input), 0, TEST_K, TEST_M,
				 EC_ENCODING_RS, LAYOUT4_FLEX_FILES_V2, 4096),
			 -EACCES);
	ck_assert_uint_eq(g_writes, 0);
	ck_assert_uint_eq(g_finalizes, 0);
	ck_assert_uint_eq(g_commits, 0);
	ck_assert_uint_eq(g_created, g_destroyed);
}
END_TEST

START_TEST(test_nonanonymous_loose_token_refused_before_session)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_NONANON_LOOSE_TOKEN,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_special_tight_token_refused_before_session)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_SPECIAL_TIGHT_TOKEN,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_missing_file_info_refused_before_device_resolution)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_MISSING_FILE_INFO,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

START_TEST(test_multiple_file_info_refused_before_device_resolution)
{
	uint32_t data_len;
	ck_assert_int_eq(run_proxy_nfs_read(false, LAYOUT_MULTIPLE_FILE_INFO,
					    &data_len),
			 NFS4ERR_INVAL);
	ck_assert_uint_eq(data_len, 0);
}
END_TEST

int main(void)
{
	Suite *suite = suite_create("ps_proxy_terminal_read");
	TCase *tc = tcase_create("offline-layout");
	tcase_add_test(tc, test_terminal_shard_reaches_nfs_read_result);
	tcase_add_test(tc, test_ordinary_shard_failure_remains_reconstructable);
	tcase_add_test(tc, test_replicated_range_uses_same_offset_copies);
	tcase_add_test(tc, test_replicated_partial_range_updates_both_copies);
	tcase_add_test(tc, test_replicated_partial_write_refuses_missing_guard);
	tcase_add_test(
		tc, test_replicated_partial_write_refuses_divergent_replicas);
	tcase_add_test(tc, test_replicated_read_tolerates_missing_replica);
	tcase_add_test(tc,
		       test_replicated_range_read_refuses_lost_error_custody);
	tcase_add_test(tc,
		       test_replicated_whole_read_refuses_lost_error_custody);
	tcase_add_test(tc, test_replicated_read_preserves_terminal_loss);
	tcase_add_test(tc, test_replicated_read_tolerates_unconnected_copy);
	tcase_add_test(tc, test_replicated_read_refuses_no_connected_copy);
	tcase_add_test(tc, test_replicated_read_refuses_invalid_copy_authority);
	tcase_add_test(tc,
		       test_replicated_whole_read_tolerates_unresolved_copy);
	tcase_add_test(tc,
		       test_replicated_partial_write_refuses_unconnected_copy);
	tcase_add_test(tc, test_replicated_range_read_refuses_divergent_copies);
	tcase_add_test(tc, test_replicated_whole_read_refuses_divergent_copies);
#if SIZE_MAX > UINT32_MAX
	tcase_add_test(tc, test_whole_file_read_offset_refuses_before_ds_io);
#endif
	tcase_add_test(tc,
		       test_wrong_encoding_refused_before_device_resolution);
	tcase_add_test(tc,
		       test_wrong_geometry_refused_before_device_resolution);
	tcase_add_test(tc, test_extra_stripe_refused_before_device_resolution);
	tcase_add_test(tc, test_extra_mirror_refused_before_device_resolution);
	tcase_add_test(tc,
		       test_refresh_geometry_change_refuses_reused_sessions);
	tcase_add_test(tc, test_refresh_device_change_refuses_reused_sessions);
	tcase_add_test(tc, test_tight_chunk_read_uses_paired_data_token);
	tcase_add_test(tc, test_chunk_read_refuses_missing_mds_trust_ack);
	tcase_add_test(tc, test_chunk_read_refuses_missing_ds_trust_ack);
	tcase_add_test(tc,
		       test_tight_chunk_write_lifecycle_uses_paired_data_token);
	tcase_add_test(
		tc, test_loose_chunk_write_preflights_all_mirror_credentials);
	tcase_add_test(tc,
		       test_nonanonymous_loose_token_refused_before_session);
	tcase_add_test(tc, test_special_tight_token_refused_before_session);
	tcase_add_test(tc,
		       test_missing_file_info_refused_before_device_resolution);
	tcase_add_test(
		tc, test_multiple_file_info_refused_before_device_resolution);
	tcase_set_timeout(tc, 15);
	suite_add_tcase(suite, tc);
	TCase *pt = tcase_create("passthrough-refusal");
	tcase_add_test(pt, test_passthrough_range_read_refuses_chunk_path);
	tcase_add_test(pt, test_passthrough_one_copy_refuses_chunk_path);
	tcase_add_test(pt, test_passthrough_range_write_refuses_chunk_path);
	suite_add_tcase(suite, pt);
	SRunner *runner = srunner_create(suite);
	srunner_run_all(runner, CK_NORMAL);
	int failed = srunner_ntests_failed(runner);
	srunner_free(runner);
	return failed ? EXIT_FAILURE : EXIT_SUCCESS;
}
