/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

/*
 * NFSv3 data server I/O for the EC demo client.
 *
 * Connects to a data server with AUTH_SYS credentials (synthetic
 * uid/gid from the Flex Files layout) and does READ/WRITE using
 * the filehandle from LAYOUTGET.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <rpc/rpc.h>
#include <rpc/auth.h>

#include "reffs/source_bind.h"

#include "nfsv3_xdr.h"
#include "ec_client.h"

#define DS_RPC_TIMEOUT_SEC 30

/* ------------------------------------------------------------------ */
/* Connect / disconnect                                                */
/* ------------------------------------------------------------------ */

int ds_connect(struct ds_conn *dc, const struct ec_device *dev, uint32_t uid,
	       uint32_t gid, const char *source_ip)
{
	memset(dc, 0, sizeof(*dc));

	bool want_manual = (dev->ed_port > 0 && dev->ed_port != 2049) ||
			   (source_ip && source_ip[0] != '\0');

	/*
	 * Two paths:
	 *
	 *   1. Non-default port OR source_ip set -- own the socket so we
	 *      can either bypass portmap (non-default port; cross-host
	 *      bench setups pack multiple DSes on one host with
	 *      register_with_rpcbind=false) or bind() the local source
	 *      address before connect.  Default to port 2049 when only
	 *      source_ip is set.  This is the only way to control the
	 *      source: libtirpc's clnt_create internally creates and
	 *      connects the socket itself and offers no hook to override
	 *      the source.
	 *
	 *   2. Default port (2049) AND no source_ip -- hand the host
	 *      string to libtirpc's portmap-driven path.  Byte-identical
	 *      to the pre-source-IP behaviour.
	 */
	if (want_manual) {
		struct sockaddr_in sin;
		struct addrinfo hints = {
			.ai_family = AF_INET,
			.ai_socktype = SOCK_STREAM,
		};
		struct addrinfo *res = NULL;

		if (getaddrinfo(dev->ed_host, NULL, &hints, &res) != 0 || !res)
			return -ECONNREFUSED;

		sin = *(struct sockaddr_in *)res->ai_addr;
		freeaddrinfo(res);
		sin.sin_port = htons(dev->ed_port ? dev->ed_port : 2049);

		int fd = -1;

		if (source_ip && source_ip[0] != '\0') {
			/*
			 * Set up the socket ourselves so source_bind +
			 * connect can run before handing the connected fd
			 * to clnttcp_create.
			 */
			fd = socket(AF_INET, SOCK_STREAM, 0);
			if (fd < 0)
				return -ECONNREFUSED;
			if (source_bind(fd, source_ip, "ds_connect") < 0) {
				close(fd);
				return -ECONNREFUSED;
			}
			if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) <
			    0) {
				close(fd);
				return -ECONNREFUSED;
			}
		} else {
			fd = RPC_ANYSOCK;
		}

		dc->dc_clnt =
			clnttcp_create(&sin, NFS3_PROGRAM, NFS_V3, &fd, 0, 0);
		if (!dc->dc_clnt && fd >= 0)
			close(fd);
	} else {
		dc->dc_clnt =
			clnt_create(dev->ed_host, NFS3_PROGRAM, NFS_V3, "tcp");
	}
	if (!dc->dc_clnt)
		return -ECONNREFUSED;

	/* Set AUTH_SYS with the synthetic uid/gid from the layout. */
	AUTH *auth = authunix_create("ec_demo", uid, gid, 0, NULL);

	if (auth) {
		auth_destroy(dc->dc_clnt->cl_auth);
		dc->dc_clnt->cl_auth = auth;
	}

	return 0;
}

void ds_disconnect(struct ds_conn *dc)
{
	if (dc->dc_clnt) {
		clnt_destroy(dc->dc_clnt);
		dc->dc_clnt = NULL;
	}
}

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static nfs_fh3 make_fh3(const uint8_t *fh, uint32_t len)
{
	nfs_fh3 f;

	f.data.data_val = (char *)fh;
	f.data.data_len = len;
	return f;
}

/* ------------------------------------------------------------------ */
/* WRITE                                                               */
/* ------------------------------------------------------------------ */

int ds_write(struct ds_conn *dc, const uint8_t *fh, uint32_t fh_len,
	     uint64_t offset, const uint8_t *data, uint32_t len)
{
	WRITE3args args;
	WRITE3res res;
	struct timeval tv = { .tv_sec = DS_RPC_TIMEOUT_SEC, .tv_usec = 0 };
	enum clnt_stat rpc_stat;

	memset(&args, 0, sizeof(args));
	memset(&res, 0, sizeof(res));

	args.file = make_fh3(fh, fh_len);
	args.offset = offset;
	args.count = len;
	args.stable = FILE_SYNC;
	args.data.data_val = (char *)data;
	args.data.data_len = len;

	rpc_stat = clnt_call(dc->dc_clnt, NFSPROC3_WRITE,
			     (xdrproc_t)xdr_WRITE3args, (caddr_t)&args,
			     (xdrproc_t)xdr_WRITE3res, (caddr_t)&res, tv);

	if (rpc_stat != RPC_SUCCESS) {
		fprintf(stderr, "ds_write: clnt_call failed: rpc_stat=%d\n",
			rpc_stat);
		xdr_free((xdrproc_t)xdr_WRITE3res, (caddr_t)&res);
		return -EIO;
	}

	if (res.status != NFS3_OK) {
		fprintf(stderr, "ds_write: NFS3 error: status=%d\n",
			res.status);
		xdr_free((xdrproc_t)xdr_WRITE3res, (caddr_t)&res);
		return -EIO;
	}
	WRITE3resok *ok = &res.WRITE3res_u.resok;

	/* A short write or a weaker stability promise is not completion. */
	if (ok->count != len || ok->committed != FILE_SYNC) {
		fprintf(stderr,
			"ds_write: incomplete receipt: count=%u requested=%u committed=%d\n",
			ok->count, len, ok->committed);
		xdr_free((xdrproc_t)xdr_WRITE3res, (caddr_t)&res);
		return -EIO;
	}

	xdr_free((xdrproc_t)xdr_WRITE3res, (caddr_t)&res);
	return 0;
}

/* ------------------------------------------------------------------ */
/* READ                                                                */
/* ------------------------------------------------------------------ */

int ds_read(struct ds_conn *dc, const uint8_t *fh, uint32_t fh_len,
	    uint64_t offset, uint8_t *data, uint32_t len, uint32_t *nread)
{
	READ3args args;
	READ3res res;
	struct timeval tv = { .tv_sec = DS_RPC_TIMEOUT_SEC, .tv_usec = 0 };
	enum clnt_stat rpc_stat;
	uint32_t total = 0;

	if (!nread || (len && !data))
		return -EINVAL;
	*nread = 0;
	if (!len)
		return 0;

	while (total < len) {
		READ3resok *ok;
		uint32_t want = len - total;
		uint32_t got;
		bool eof;

		if (offset > UINT64_MAX - total)
			return -EOVERFLOW;
		memset(&args, 0, sizeof(args));
		memset(&res, 0, sizeof(res));
		args.file = make_fh3(fh, fh_len);
		args.offset = offset + total;
		args.count = want;
		rpc_stat = clnt_call(dc->dc_clnt, NFSPROC3_READ,
				     (xdrproc_t)xdr_READ3args, (caddr_t)&args,
				     (xdrproc_t)xdr_READ3res, (caddr_t)&res,
				     tv);
		if (rpc_stat != RPC_SUCCESS) {
			xdr_free((xdrproc_t)xdr_READ3res, (caddr_t)&res);
			return -EIO;
		}
		if (res.status != NFS3_OK) {
			xdr_free((xdrproc_t)xdr_READ3res, (caddr_t)&res);
			return -EIO;
		}
		ok = &res.READ3res_u.resok;
		got = ok->count;
		eof = ok->eof;
		if (got != ok->data.data_len || got > want ||
		    (got && !ok->data.data_val)) {
			xdr_free((xdrproc_t)xdr_READ3res, (caddr_t)&res);
			return -EIO;
		}
		if (got)
			memcpy(data + total, ok->data.data_val, got);
		total += got;
		xdr_free((xdrproc_t)xdr_READ3res, (caddr_t)&res);
		if (eof)
			break;
		if (!got)
			return -EIO;
	}
	*nread = total;
	return 0;
}
