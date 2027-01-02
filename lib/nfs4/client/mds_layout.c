/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * Layout operations for the EC demo client.
 *
 * LAYOUTGET returns a Flex Files layout with mirror/device info.
 * GETDEVICEINFO resolves device IDs to data server addresses.
 * LAYOUTRETURN returns the layout when done.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <rpc/rpc.h>
#include <rpc/xdr.h>

#include "nfsv42_xdr.h"
#include "ec_client.h"
#include "nfs4/chunk_checksum.h"

/* Both MDS layout and device requests cap their opaque reply bodies. */
#define EC_MDS_REPLY_MAXCOUNT 65536U

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/*
 * Parse a universal address "h1.h2.h3.h4.p1.p2" into host:port.
 */
static int parse_uaddr(const char *uaddr, char *host, size_t hostsz,
		       uint16_t *port)
{
	unsigned int h1, h2, h3, h4, p1, p2;

	if (sscanf(uaddr, "%u.%u.%u.%u.%u.%u", &h1, &h2, &h3, &h4, &p1, &p2) !=
	    6)
		return -EINVAL;

	snprintf(host, hostsz, "%u.%u.%u.%u", h1, h2, h3, h4);
	*port = (uint16_t)((p1 << 8) | p2);
	return 0;
}

/*
 * Parse a numeric UID/GID string (e.g., "1024") to uint32_t.
 */
static uint32_t parse_owner_id(const char *str, uint32_t len)
{
	char buf[32];
	uint32_t copy_len = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;

	/* XDR represents an empty owner string with a NULL value pointer. */
	if (copy_len)
		memcpy(buf, str, copy_len);
	buf[copy_len] = '\0';
	return (uint32_t)strtoul(buf, NULL, 10);
}

/* The prototype can present synthetic AUTH_SYS IDs only when the layout
 * supplies exact decimal values.  Leave other owner strings unusable on
 * loose coupling; a partial strtoul conversion must not become a credential. */
static bool parse_synthetic_id(const char *str, uint32_t len, uint32_t *id)
{
	uint32_t value = 0;

	if (!str || !len || len > 10 || (len > 1 && str[0] == '0'))
		return false;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t digit;

		if (str[i] < '0' || str[i] > '9')
			return false;
		digit = str[i] - '0';
		if (value > (UINT32_MAX - digit) / 10)
			return false;
		value = value * 10 + digit;
	}
	*id = value;
	return true;
}

/*
 * Enumerate which CHECKSUM_ALG_* values this
 * client knows how to compute end-to-end.
 *
 * Keep layout acceptance tied to the common computation dispatcher.
 * This prevents the client from accepting an algorithm that its CHUNK
 * I/O path cannot verify.
 */
int ec_layout_validate_checksums(const struct ec_layout *layout,
				 uint32_t *bad_mirror_out)
{
	if (!layout || !layout->el_mirrors)
		return 0;
	for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
		uint32_t alg = layout->el_mirrors[i].em_checksum_algorithm;

		if (!chunk_checksum_supported(alg)) {
			if (bad_mirror_out)
				*bad_mirror_out = i;
			return -ENOTSUP;
		}
	}
	return 0;
}

/* Flatten one canonical PASSTHROUGH or REPLICATED copy per layout mirror.
 * Other encoded layouts retain their single-mirror, multiple-DS shape. */
int ec_layout_decode_ffv2(const ffv2_layout4 *ffl, struct ec_layout *layout)
{
	uint32_t nmirrors = ffl->ffv2l_mirrors.ffv2l_mirrors_len;
	const ffv2_mirror4 *m0, *m;
	const ffv2_data_protection4 *protection;
	bool passthrough, replicated, per_mirror;
	uint32_t nds = 0, idx = 0;

	if (!nmirrors || !ffl->ffv2l_mirrors.ffv2l_mirrors_val)
		return -ENODATA;
	m0 = &ffl->ffv2l_mirrors.ffv2l_mirrors_val[0];
	layout->el_flags = ffl->ffv2l_flags;
	layout->el_coding_type = m0->ffv2m_encoding_type_data.ffv2etd_encoding;
	passthrough = layout->el_coding_type == FFV2_ENCODING_PASSTHROUGH;
	replicated = layout->el_coding_type == FFV2_ENCODING_REPLICATED;
	per_mirror = passthrough || replicated;
	switch (layout->el_coding_type) {
	case FFV2_ENCODING_PASSTHROUGH:
		protection =
			&m0->ffv2m_encoding_type_data.ffv2_encoding_type_data4_u
				 .ffv2etd_passthrough_protection;
		break;
	case FFV2_ENCODING_REPLICATED:
		protection =
			&m0->ffv2m_encoding_type_data.ffv2_encoding_type_data4_u
				 .ffv2etd_replicated_protection;
		break;
	default:
		protection =
			&m0->ffv2m_encoding_type_data.ffv2_encoding_type_data4_u
				 .ffv2etd_protection;
		break;
	}
	layout->el_k = protection->ffv2dp_data;
	layout->el_m = protection->ffv2dp_parity;
	layout->el_nstripes = m0->ffv2m_stripes.ffv2m_stripes_len;
	layout->el_nlayout_mirrors = nmirrors;
	layout->el_chunk_size = m0->ffv2m_striping_unit_size;
	layout->el_stripe_unit = m0->ffv2m_striping_unit_size;
	if (per_mirror) {
		if (layout->el_k != (passthrough ? 1 : nmirrors) ||
		    layout->el_m != (passthrough ? nmirrors - 1 : 0) ||
		    !layout->el_chunk_size ||
		    (m0->ffv2m_striping != FFV2_STRIPING_NONE &&
		     m0->ffv2m_striping != FFV2_STRIPING_SPARSE &&
		     m0->ffv2m_striping != FFV2_STRIPING_DENSE) ||
		    (m0->ffv2m_striping == FFV2_STRIPING_NONE &&
		     layout->el_chunk_size != 1))
			return -EINVAL;
		for (uint32_t i = 0; i < nmirrors; i++) {
			const ffv2_data_protection4 *p;
			const ffv2_stripes4 *stripe;

			m = &ffl->ffv2l_mirrors.ffv2l_mirrors_val[i];
			p = passthrough ?
				    &m->ffv2m_encoding_type_data
					     .ffv2_encoding_type_data4_u
					     .ffv2etd_passthrough_protection :
				    &m->ffv2m_encoding_type_data
					     .ffv2_encoding_type_data4_u
					     .ffv2etd_replicated_protection;
			if (m->ffv2m_encoding_type_data.ffv2etd_encoding !=
				    layout->el_coding_type ||
			    p->ffv2dp_data != layout->el_k ||
			    p->ffv2dp_parity != layout->el_m ||
			    m->ffv2m_stripes.ffv2m_stripes_len != 1 ||
			    !m->ffv2m_stripes.ffv2m_stripes_val ||
			    m->ffv2m_striping != m0->ffv2m_striping ||
			    m->ffv2m_striping_unit_size !=
				    layout->el_chunk_size)
				return -EINVAL;
			stripe = &m->ffv2m_stripes.ffv2m_stripes_val[0];
			if (stripe->ffv2s_data_servers.ffv2s_data_servers_len !=
				    1 ||
			    !stripe->ffv2s_data_servers.ffv2s_data_servers_val)
				return -EINVAL;
		}
		nds = nmirrors;
	} else {
		for (uint32_t s = 0; s < layout->el_nstripes; s++)
			nds += m0->ffv2m_stripes.ffv2m_stripes_val[s]
				       .ffv2s_data_servers
				       .ffv2s_data_servers_len;
	}
	if (!nds)
		return -EINVAL;
	layout->el_nmirrors = nds;
	layout->el_mirrors = calloc(nds, sizeof(struct ec_mirror));
	if (!layout->el_mirrors)
		return -ENOMEM;
	for (uint32_t s = 0; s < (per_mirror ? nmirrors : layout->el_nstripes);
	     s++) {
		const ffv2_stripes4 *st;

		m = per_mirror ? &ffl->ffv2l_mirrors.ffv2l_mirrors_val[s] : m0;
		st = &m->ffv2m_stripes.ffv2m_stripes_val[per_mirror ? 0 : s];
		for (uint32_t d = 0;
		     d < st->ffv2s_data_servers.ffv2s_data_servers_len; d++) {
			const ffv2_data_server4 *ds =
				&st->ffv2s_data_servers
					 .ffv2s_data_servers_val[d];
			struct ec_mirror *em = &layout->el_mirrors[idx++];

			memcpy(em->em_deviceid, ds->ffv2ds_deviceid,
			       sizeof(deviceid4));
			em->em_efficiency = ds->ffv2ds_efficiency;
			em->em_flags = ds->ffv2ds_flags;
			em->em_checksum_algorithm = m->ffv2m_checksum_algorithm;
			em->em_client_id = m->ffv2m_client_id;
			if (ds->ffv2ds_file_info.ffv2ds_file_info_len == 1 &&
			    ds->ffv2ds_file_info.ffv2ds_file_info_val) {
				const ffv2_file_info4 *fi =
					&ds->ffv2ds_file_info
						 .ffv2ds_file_info_val[0];
				const nfs_fh4 *fh = &fi->ffv2fi_fh_vers;

				memcpy(&em->em_data_stateid,
				       &fi->ffv2fi_stateid,
				       sizeof(em->em_data_stateid));
				em->em_data_stateid_present = true;
				if (fh->nfs_fh4_len > 0 &&
				    fh->nfs_fh4_len <= sizeof(em->em_fh) &&
				    fh->nfs_fh4_val) {
					em->em_fh_len = fh->nfs_fh4_len;
					memcpy(em->em_fh, fh->nfs_fh4_val,
					       em->em_fh_len);
				}
			}
			em->em_synthetic_ids_valid =
				parse_synthetic_id(
					ds->ffv2ds_user.utf8string_val,
					ds->ffv2ds_user.utf8string_len,
					&em->em_uid) &&
				parse_synthetic_id(
					ds->ffv2ds_group.utf8string_val,
					ds->ffv2ds_group.utf8string_len,
					&em->em_gid);
		}
	}
	return 0;
}

/* Transfer allocations only after the entire bounded XDR body decodes. */
int ec_layout_decode_ffv2_body(const void *body, size_t length,
			       ffv2_layout4 *decoded)
{
	ffv2_layout4 scratch = { 0 };
	XDR xdrs;
	bool valid;

	if (!body || !decoded || !length || length > EC_MDS_REPLY_MAXCOUNT)
		return -EINVAL;
	xdrmem_create(&xdrs, (char *)body, (u_int)length, XDR_DECODE);
	valid = xdr_ffv2_layout4(&xdrs, &scratch);
	if (valid)
		valid = xdr_getpos(&xdrs) == length;
	xdr_destroy(&xdrs);
	if (!valid) {
		/* A partial decode may have allocated nested arrays. */
		xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&scratch);
		return -EIO;
	}
	*decoded = scratch;
	return 0;
}

/* ------------------------------------------------------------------ */
/* LAYOUTGET                                                           */
/* ------------------------------------------------------------------ */

int mds_layout_get(struct mds_session *ms, struct mds_file *mf,
		   layoutiomode4 iomode, layouttype4 layout_type,
		   const struct authunix_parms *creds, struct ec_layout *layout)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	memset(layout, 0, sizeof(*layout));

	/* SEQUENCE + PUTFH + LAYOUTGET = 3 ops */
	ret = mds_compound_init(&mc, 3, "layoutget");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ms);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}
	slot->nfs_argop4_u.opputfh.object = mf->mf_fh;

	slot = mds_compound_add_op(&mc, OP_LAYOUTGET);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	LAYOUTGET4args *lg_args = &slot->nfs_argop4_u.oplayoutget;

	lg_args->loga_signal_layout_avail = false;
	lg_args->loga_layout_type = layout_type;
	lg_args->loga_iomode = iomode;
	lg_args->loga_offset = 0;
	lg_args->loga_length = 0xFFFFFFFFFFFFFFFFULL; /* entire file */
	lg_args->loga_minlength = 0;
	memcpy(&lg_args->loga_stateid, &mf->mf_stateid, sizeof(stateid4));
	lg_args->loga_maxcount = EC_MDS_REPLY_MAXCOUNT;

	ret = mds_compound_send_with_auth(&mc, ms, creds);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	/* Parse LAYOUTGET result (op index 2). */
	nfs_resop4 *lg_res = mds_compound_result(&mc, 2);

	if (!lg_res ||
	    lg_res->nfs_resop4_u.oplayoutget.logr_status != NFS4_OK) {
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	LAYOUTGET4resok *resok =
		&lg_res->nfs_resop4_u.oplayoutget.LAYOUTGET4res_u.logr_resok4;

	memcpy(&layout->el_stateid, &resok->logr_stateid, sizeof(stateid4));
	layout->el_layout_type = layout_type;

	if (resok->logr_layout.logr_layout_len < 1) {
		mds_compound_fini(&mc);
		return -ENODATA;
	}

	layout4 *lo = &resok->logr_layout.logr_layout_val[0];
	layout_content4 *loc = &lo->lo_content;
	XDR xdrs;

	if (layout_type == LAYOUT4_FLEX_FILES_V2) {
		/* ---- Flex Files v2 ---- */
		ffv2_layout4 ffl;

		memset(&ffl, 0, sizeof(ffl));
		ret = ec_layout_decode_ffv2_body(loc->loc_body.loc_body_val,
						 loc->loc_body.loc_body_len,
						 &ffl);
		if (ret) {
			mds_compound_fini(&mc);
			return ret;
		}

		if (ffl.ffv2l_mirrors.ffv2l_mirrors_len < 1) {
			xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&ffl);
			mds_compound_fini(&mc);
			return -ENODATA;
		}

		ret = ec_layout_decode_ffv2(&ffl, layout);
		xdr_free((xdrproc_t)xdr_ffv2_layout4, (caddr_t)&ffl);
		if (ret) {
			ec_layout_free(layout);
			mds_compound_fini(&mc);
			return ret;
		}

		/*
		 * This client has neither proxy translation nor unavailable-shard
		 * reconstruction.  A flagged position must not be treated as an
		 * ordinary data server merely because its XDR decoded.  We do not
		 * negotiate the trusted-stateid feature required for unavailable
		 * positions, so a peer must not send one in our layout view.
		 */
		for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
			struct ec_mirror *em = &layout->el_mirrors[i];

			if (!em->em_data_stateid_present || !em->em_fh_len) {
				(void)mds_layout_return(ms, mf, creds, layout);
				ec_layout_free(layout);
				mds_compound_fini(&mc);
				return -EINVAL;
			}
			uint32_t flags = em->em_flags;

			if (!(flags &
			      ~(FFV2_DS_FLAGS_ACTIVE | FFV2_DS_FLAGS_PARITY |
				FFV2_DS_FLAGS_REPAIR)))
				continue;
			fprintf(stderr,
				"mds_layout_get: unsupported v2 data-server flags 0x%x at position %u\n",
				flags, i);
			(void)mds_layout_return(ms, mf, creds, layout);
			ec_layout_free(layout);
			mds_compound_fini(&mc);
			return -ENOTSUP;
		}

		/*
		 * Validate every mirror's
		 * checksum algorithm against the client's supported set.
		 * Cleaning up internally keeps the caller's contract
		 * simple: a non-zero return from mds_layout_get always
		 * means "do nothing further with `layout`" -- in
		 * particular, do NOT call mds_layout_return on it.
		 * ec_layout_free memsets the struct so a defensive
		 * caller that calls it anyway sees a no-op.
		 */
		uint32_t bad_mirror = 0;
		int vret = ec_layout_validate_checksums(layout, &bad_mirror);

		if (vret == -ENOTSUP) {
			uint32_t bad_alg = layout->el_mirrors[bad_mirror]
						   .em_checksum_algorithm;

			fprintf(stderr,
				"mds_layout_get: mirror %u declares "
				"checksum algorithm %u which this client "
				"does not implement; returning layout with "
				"NFS4ERR_LAYOUT_CHECKSUM_NOT_SUPPORTED\n",
				bad_mirror, bad_alg);
			/*
			 * Best-effort error reporting -- the goal is to
			 * let the MDS know we are walking away from this
			 * grant; failure to deliver that notice just
			 * means the layout sits until lease expiry.
			 */
			(void)mds_layout_error(
				ms, mf, layout, bad_mirror,
				NFS4ERR_LAYOUT_CHECKSUM_NOT_SUPPORTED,
				OP_LAYOUTGET);
			(void)mds_layout_return(ms, mf, creds, layout);
			ec_layout_free(layout);
			mds_compound_fini(&mc);
			return -ENOTSUP;
		}
	} else {
		/* ---- Flex Files v1 ---- */
		ff_layout4 ffl;

		memset(&ffl, 0, sizeof(ffl));
		xdrmem_create(&xdrs, loc->loc_body.loc_body_val,
			      loc->loc_body.loc_body_len, XDR_DECODE);
		if (!xdr_ff_layout4(&xdrs, &ffl)) {
			xdr_destroy(&xdrs);
			mds_compound_fini(&mc);
			return -EIO;
		}
		xdr_destroy(&xdrs);

		layout->el_stripe_unit = ffl.ffl_stripe_unit;
		layout->el_nmirrors = ffl.ffl_mirrors.ffl_mirrors_len;
		layout->el_mirrors =
			calloc(layout->el_nmirrors, sizeof(struct ec_mirror));
		if (!layout->el_mirrors) {
			xdr_free((xdrproc_t)xdr_ff_layout4, (caddr_t)&ffl);
			mds_compound_fini(&mc);
			return -ENOMEM;
		}

		for (uint32_t i = 0; i < layout->el_nmirrors; i++) {
			ff_mirror4 *m = &ffl.ffl_mirrors.ffl_mirrors_val[i];

			if (m->ffm_data_servers.ffm_data_servers_len < 1)
				continue;

			ff_data_server4 *ds =
				&m->ffm_data_servers.ffm_data_servers_val[0];
			struct ec_mirror *em = &layout->el_mirrors[i];

			memcpy(em->em_deviceid, ds->ffds_deviceid,
			       sizeof(deviceid4));
			em->em_efficiency = ds->ffds_efficiency;

			if (ds->ffds_fh_vers.ffds_fh_vers_len > 0) {
				nfs_fh4 *fh =
					&ds->ffds_fh_vers.ffds_fh_vers_val[0];

				em->em_fh_len = fh->nfs_fh4_len;
				if (em->em_fh_len > sizeof(em->em_fh))
					em->em_fh_len = sizeof(em->em_fh);
				memcpy(em->em_fh, fh->nfs_fh4_val,
				       em->em_fh_len);
			}

			em->em_uid =
				parse_owner_id(ds->ffds_user.utf8string_val,
					       ds->ffds_user.utf8string_len);
			em->em_gid =
				parse_owner_id(ds->ffds_group.utf8string_val,
					       ds->ffds_group.utf8string_len);
		}

		xdr_free((xdrproc_t)xdr_ff_layout4, (caddr_t)&ffl);
	}

	mds_compound_fini(&mc);
	return 0;
}

/* ------------------------------------------------------------------ */
/* GETDEVICEINFO                                                       */
/* ------------------------------------------------------------------ */

int ec_v2_single_tuple_coupling(const ffv2_device_addr4 *addr,
				bool *trusted_stateid)
{
	const uint32_t known = FFV2_COUPLING_TIGHTLY_COUPLED |
			       FFV2_COUPLING_TRUSTED_STATEID;
	const ffv2_device_versions4 *ver;
	uint32_t coupling;

	if (!addr || !trusted_stateid ||
	    addr->ffv2da_versions.ffv2da_versions_len != 1 ||
	    !addr->ffv2da_versions.ffv2da_versions_val)
		return -ENOTSUP;
	ver = &addr->ffv2da_versions.ffv2da_versions_val[0];
	coupling = ver->ffv2dv_coupling;
	if (ver->ffv2dv_version != 4 || ver->ffv2dv_minorversion != 2 ||
	    (coupling & ~known) || coupling == FFV2_COUPLING_TIGHTLY_COUPLED)
		return -ENOTSUP;
	*trusted_stateid = !!(coupling & FFV2_COUPLING_TRUSTED_STATEID);
	return 0;
}

/* Decode one exact device body; publish only the selected complete variant. */
int ec_device_addr_decode_body(const void *body, size_t length, bool is_v2,
			       ff_device_addr4 *v1, ffv2_device_addr4 *v2)
{
	XDR xdrs;
	bool valid;

	if (!body || !length || length > EC_MDS_REPLY_MAXCOUNT ||
	    (is_v2 ? !v2 : !v1))
		return -EINVAL;
	xdrmem_create(&xdrs, (char *)body, (u_int)length, XDR_DECODE);
	if (is_v2) {
		ffv2_device_addr4 scratch = { 0 };

		valid = xdr_ffv2_device_addr4(&xdrs, &scratch);
		if (valid)
			valid = xdr_getpos(&xdrs) == length;
		xdr_destroy(&xdrs);
		if (!valid) {
			xdr_free((xdrproc_t)xdr_ffv2_device_addr4,
				 (caddr_t)&scratch);
			return -EIO;
		}
		*v2 = scratch;
	} else {
		ff_device_addr4 scratch = { 0 };

		valid = xdr_ff_device_addr4(&xdrs, &scratch);
		if (valid)
			valid = xdr_getpos(&xdrs) == length;
		xdr_destroy(&xdrs);
		if (!valid) {
			xdr_free((xdrproc_t)xdr_ff_device_addr4,
				 (caddr_t)&scratch);
			return -EIO;
		}
		*v1 = scratch;
	}
	return 0;
}

int mds_getdeviceinfo(struct mds_session *ms, const deviceid4 devid,
		      layouttype4 layout_type, struct ec_device *dev)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	memset(dev, 0, sizeof(*dev));

	/* SEQUENCE + GETDEVICEINFO = 2 ops */
	ret = mds_compound_init(&mc, 2, "getdeviceinfo");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ms);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	slot = mds_compound_add_op(&mc, OP_GETDEVICEINFO);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	GETDEVICEINFO4args *gdi_args = &slot->nfs_argop4_u.opgetdeviceinfo;
	memcpy(gdi_args->gdia_device_id, devid, sizeof(deviceid4));
	gdi_args->gdia_layout_type = layout_type;
	gdi_args->gdia_maxcount = EC_MDS_REPLY_MAXCOUNT;
	memset(&gdi_args->gdia_notify_types, 0, sizeof(bitmap4));

	ret = mds_compound_send(&mc, ms);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	nfs_resop4 *gdi_res = mds_compound_result(&mc, 1);

	if (!gdi_res ||
	    gdi_res->nfs_resop4_u.opgetdeviceinfo.gdir_status != NFS4_OK) {
		mds_compound_fini(&mc);
		return -EREMOTEIO;
	}

	GETDEVICEINFO4resok *resok = &gdi_res->nfs_resop4_u.opgetdeviceinfo
					      .GETDEVICEINFO4res_u.gdir_resok4;

	device_addr4 *da = &resok->gdir_device_addr;

	/*
	 * The device address body is layout-type specific.  A v2 layout
	 * carries ffv2_device_addr4, whose per-version entry replaces
	 * v1's bool ffdv_tightly_coupled with the ffv2dv_coupling
	 * bitmask; decoding one as the other would misread the tail of
	 * the structure.
	 */
	bool is_v2 = layout_type == LAYOUT4_FLEX_FILES_V2;
	ff_device_addr4 ffda;
	ffv2_device_addr4 ffv2da;
	multipath_list4 *netaddrs;

	memset(&ffda, 0, sizeof(ffda));
	memset(&ffv2da, 0, sizeof(ffv2da));
	ret = ec_device_addr_decode_body(da->da_addr_body.da_addr_body_val,
					 da->da_addr_body.da_addr_body_len,
					 is_v2, &ffda, &ffv2da);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	netaddrs = is_v2 ? &ffv2da.ffv2da_netaddrs : &ffda.ffda_netaddrs;

	/* Extract the first network address. */
	if (netaddrs->multipath_list4_len > 0) {
		netaddr4 *na = &netaddrs->multipath_list4_val[0];

		/*
		 * na_r_addr is a universal address like "192.168.1.1.8.1"
		 * where 8.1 means port 2049 (8*256 + 1).
		 */
		ret = parse_uaddr(na->na_r_addr, dev->ed_host,
				  sizeof(dev->ed_host), &dev->ed_port);
	} else {
		ret = -ENODATA;
	}

	/* One selected v2 tuple must match the single file-info entry. */
	if (ret == 0 && is_v2) {
		ret = ec_v2_single_tuple_coupling(&ffv2da,
						  &dev->ed_tight_coupled);
	} else if (ret == 0) {
		for (u_int v = 0; v < ffda.ffda_versions.ffda_versions_len;
		     v++) {
			ff_device_versions4 *ver =
				&ffda.ffda_versions.ffda_versions_val[v];

			if (ver->ffdv_version == 4 &&
			    ver->ffdv_minorversion == 2 &&
			    ver->ffdv_tightly_coupled) {
				dev->ed_tight_coupled = true;
				break;
			}
		}
	}

	if (is_v2)
		xdr_free((xdrproc_t)xdr_ffv2_device_addr4, (caddr_t)&ffv2da);
	else
		xdr_free((xdrproc_t)xdr_ff_device_addr4, (caddr_t)&ffda);
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* LAYOUTRETURN                                                        */
/* ------------------------------------------------------------------ */

/*
 * mds_chunk_repaired -- SEQ + PUTFH(mds_fh) + CHUNK_REPAIRED.
 *
 * Tells the MDS the repair landed; the server clears
 * FFV2_DS_FLAGS_REPAIR on every flagged mirror covered by the
 * range.  Wire-shape mirrors mds_layout_return (same compound
 * structure; the layout-type-specific body of LAYOUTRETURN does
 * not apply here).
 */
int mds_chunk_repaired(struct mds_session *ms, struct mds_file *mf,
		       const stateid4 *stateid, uint64_t offset, uint32_t count,
		       uint32_t owner_id)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	if (!stateid)
		return -EINVAL;

	/* SEQUENCE + PUTFH + CHUNK_REPAIRED = 3 ops */
	ret = mds_compound_init(&mc, 3, "chunk_repaired");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ms);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}
	slot->nfs_argop4_u.opputfh.object = mf->mf_fh;

	slot = mds_compound_add_op(&mc, OP_CHUNK_REPAIRED);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	CHUNK_REPAIRED4args *cpa = &slot->nfs_argop4_u.opchunk_repair;

	memcpy(&cpa->cpa_stateid, stateid, sizeof(stateid4));
	cpa->cpa_offset = offset;
	cpa->cpa_count = count;
	/*
	 * The server's CHUNK_REPAIRED handler only checks that
	 * co_client_id is not a reserved sentinel (chunk_cid_is_reserved
	 * rejects NONE=0x00000000 and MDS=0xFFFFFFFF); it does not
	 * interpret the rest of the owner.  owner_id is the caller's
	 * stable identifier, so it serves for all three fields here.
	 *
	 * co_cohort_id should name the repair transaction once cohorts
	 * are assigned at write time; using owner_id keeps this
	 * self-consistent until then, and the server does not compare it.
	 */
	cpa->cpa_owner.co_cohort_id = owner_id;
	cpa->cpa_owner.co_client_id = owner_id;
	cpa->cpa_owner.co_id = owner_id;

	ret = mds_compound_send(&mc, ms);
	if (ret == 0) {
		nfs_resop4 *res_slot = mds_compound_result(&mc, 2);

		if (!res_slot) {
			ret = -EIO;
		} else {
			nfsstat4 st =
				res_slot->nfs_resop4_u.opchunk_repair.cpr_status;

			if (st != NFS4_OK)
				ret = -EIO;
		}
	}

	/* PUTFH borrowed mf->mf_fh; do not let fini double-free. */
	if (mc.mc_args.argarray.argarray_len > 1) {
		nfs_argop4 *pfh = &mc.mc_args.argarray.argarray_val[1];
		pfh->nfs_argop4_u.opputfh.object.nfs_fh4_val = NULL;
	}

	mds_compound_fini(&mc);
	return ret;
}

int mds_layout_return(struct mds_session *ms, struct mds_file *mf,
		      const struct authunix_parms *creds,
		      struct ec_layout *layout)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	/* An empty FFv2 body would falsely claim all reported I/O replayed. */
	if (layout->el_layout_type == LAYOUT4_FLEX_FILES_V2 &&
	    layout->el_io_error_pending)
		return -EOPNOTSUPP;

	/* SEQUENCE + PUTFH + LAYOUTRETURN = 3 ops */
	ret = mds_compound_init(&mc, 3, "layoutreturn");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ms);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}
	slot->nfs_argop4_u.opputfh.object = mf->mf_fh;

	slot = mds_compound_add_op(&mc, OP_LAYOUTRETURN);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	LAYOUTRETURN4args *lr_args = &slot->nfs_argop4_u.oplayoutreturn;
	lr_args->lora_reclaim = false;
	lr_args->lora_layout_type = layout->el_layout_type;
	lr_args->lora_iomode = LAYOUTIOMODE4_ANY;
	lr_args->lora_layoutreturn.lr_returntype = LAYOUTRETURN4_FILE;

	layoutreturn_file4 *lrf =
		&lr_args->lora_layoutreturn.layoutreturn4_u.lr_layout;
	lrf->lrf_offset = 0;
	lrf->lrf_length = 0xFFFFFFFFFFFFFFFFULL;
	memcpy(&lrf->lrf_stateid, &layout->el_stateid, sizeof(stateid4));

	/*
	 * lrf_body is layout-type-specific (RFC 8881 18.44.1).  For
	 * the Flex Files variants -- FFv1 (RFC 8435 5.4) and FFv2
	 * (draft-haynes-nfsv4-flexfiles-v2) -- it's a struct with two
	 * variable-length-array fields (ioerr / iostats reports).
	 * When the client has nothing to report, both arrays are
	 * empty, but the body still encodes to EIGHT bytes on the
	 * wire: two 4-byte length-zero counts.  Sending an empty
	 * opaque (lrf_body_len = 0) is a wire-encoding error: the
	 * outer opaque parses fine but the layout-type-specific
	 * decoder fails on a zero-byte input.
	 *
	 * reffs's own server tolerates the empty form, which is why
	 * this slipped through; Hammerspace Anvil correctly rejects
	 * with NFS4ERR_BADXDR (layoutreturn_prep validator).
	 */
	static char empty_ff_body[8] = { 0 }; /* two XDR-length-zero arrays */

	switch (lr_args->lora_layout_type) {
	case LAYOUT4_FLEX_FILES:
	case LAYOUT4_FLEX_FILES_V2:
		lrf->lrf_body.lrf_body_len = sizeof(empty_ff_body);
		lrf->lrf_body.lrf_body_val = empty_ff_body;
		break;
	default:
		/* Unknown layout types -- best-effort empty body.  May
		 * be rejected by strict servers; ec_demo only issues
		 * Flex Files layouts today so this default is unused. */
		lrf->lrf_body.lrf_body_len = 0;
		lrf->lrf_body.lrf_body_val = NULL;
		break;
	}

	ret = mds_compound_send_with_auth(&mc, ms, creds);
	if (!ret) {
		if (mc.mc_res.status != NFS4_OK)
			ret = -EREMOTEIO;
		else if (mc.mc_res.resarray.resarray_len != 3 ||
			 !mc.mc_res.resarray.resarray_val ||
			 mc.mc_res.resarray.resarray_val[0].resop !=
				 OP_SEQUENCE ||
			 mc.mc_res.resarray.resarray_val[1].resop != OP_PUTFH ||
			 mc.mc_res.resarray.resarray_val[2].resop !=
				 OP_LAYOUTRETURN ||
			 mc.mc_res.resarray.resarray_val[0]
					 .nfs_resop4_u.opsequence.sr_status !=
				 NFS4_OK ||
			 mc.mc_res.resarray.resarray_val[1]
					 .nfs_resop4_u.opputfh.status !=
				 NFS4_OK)
			ret = -EPROTO;
		else if (mc.mc_res.resarray.resarray_val[2]
				 .nfs_resop4_u.oplayoutreturn.lorr_status !=
			 NFS4_OK)
			ret = -EREMOTEIO;
	}
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* LAYOUTERROR                                                         */
/* ------------------------------------------------------------------ */

void ec_layout_note_io_error(struct ec_layout *layout, nfsstat4 status,
			     nfs_opnum4 opnum)
{
	if (!layout || layout->el_layout_type != LAYOUT4_FLEX_FILES_V2 ||
	    status != NFS4ERR_IO)
		return;
	switch (opnum) {
	case OP_READ:
	case OP_WRITE:
	case OP_CHUNK_READ:
	case OP_CHUNK_WRITE:
		layout->el_io_error_pending = true;
		break;
	default:
		break;
	}
}

int mds_layout_error(struct mds_session *ms, struct mds_file *mf,
		     struct ec_layout *layout, uint32_t mirror_idx,
		     nfsstat4 nfs4_status, nfs_opnum4 opnum)
{
	struct mds_compound mc;
	nfs_argop4 *slot;
	int ret;

	if (mirror_idx >= layout->el_nmirrors)
		return -EINVAL;
	/* Retain uncertainty even if sending the nonfatal hint fails. */
	ec_layout_note_io_error(layout, nfs4_status, opnum);

	/* SEQUENCE + PUTFH + LAYOUTERROR = 3 ops */
	ret = mds_compound_init(&mc, 3, "layouterror");
	if (ret)
		return ret;

	ret = mds_compound_add_sequence(&mc, ms);
	if (ret) {
		mds_compound_fini(&mc);
		return ret;
	}

	slot = mds_compound_add_op(&mc, OP_PUTFH);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}
	slot->nfs_argop4_u.opputfh.object = mf->mf_fh;

	slot = mds_compound_add_op(&mc, OP_LAYOUTERROR);
	if (!slot) {
		mds_compound_fini(&mc);
		return -ENOSPC;
	}

	LAYOUTERROR4args *le_args = &slot->nfs_argop4_u.oplayouterror;

	le_args->lea_offset = 0;
	le_args->lea_length = 0xFFFFFFFFFFFFFFFFULL;
	memcpy(&le_args->lea_stateid, &layout->el_stateid, sizeof(stateid4));

	le_args->lea_errors.lea_errors_len = 1;
	le_args->lea_errors.lea_errors_val = calloc(1, sizeof(device_error4));
	if (!le_args->lea_errors.lea_errors_val) {
		mds_compound_fini(&mc);
		return -ENOMEM;
	}

	struct ec_mirror *em = &layout->el_mirrors[mirror_idx];
	device_error4 *de = &le_args->lea_errors.lea_errors_val[0];

	memcpy(de->de_deviceid, em->em_deviceid, sizeof(deviceid4));
	de->de_status = nfs4_status;
	de->de_opnum = opnum;

	ret = mds_compound_send(&mc, ms);
	if (!ret) {
		if (mc.mc_res.status != NFS4_OK)
			ret = -EREMOTEIO;
		else if (mc.mc_res.resarray.resarray_len != 3 ||
			 !mc.mc_res.resarray.resarray_val ||
			 mc.mc_res.resarray.resarray_val[0].resop !=
				 OP_SEQUENCE ||
			 mc.mc_res.resarray.resarray_val[1].resop != OP_PUTFH ||
			 mc.mc_res.resarray.resarray_val[2].resop !=
				 OP_LAYOUTERROR ||
			 mc.mc_res.resarray.resarray_val[0]
					 .nfs_resop4_u.opsequence.sr_status !=
				 NFS4_OK ||
			 mc.mc_res.resarray.resarray_val[1]
					 .nfs_resop4_u.opputfh.status !=
				 NFS4_OK)
			ret = -EPROTO;
		else if (mc.mc_res.resarray.resarray_val[2]
				 .nfs_resop4_u.oplayouterror.ler_status !=
			 NFS4_OK)
			ret = -EREMOTEIO;
	}
	/* mds_compound_fini frees the reply and top-level request array, but
	 * does not walk nested request operands (some are caller-borrowed).
	 * This LAYOUTERROR device-error array is owned by this call. */
	free(le_args->lea_errors.lea_errors_val);
	le_args->lea_errors.lea_errors_val = NULL;
	le_args->lea_errors.lea_errors_len = 0;
	mds_compound_fini(&mc);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Cleanup                                                             */
/* ------------------------------------------------------------------ */

void ec_layout_free(struct ec_layout *layout)
{
	free(layout->el_mirrors);
	memset(layout, 0, sizeof(*layout));
}
