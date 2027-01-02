/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_IOERR_RECEIPT_H
#define _NFS4_V4_IOERR_RECEIPT_H

#include <stddef.h>
#include <stdint.h>

/* Experimental syntax only: no production LAYOUTRETURN path uses it. */
#define REFFS_V4_IOERR_RECEIPT_LEN 160U

struct reffs_v4_ioerr_receipt {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint64_t inode_no;
	uint8_t stateid[16];
	uint8_t deviceid[16];
	uint64_t offset;
	uint64_t length;
	uint32_t status;
	uint32_t opnum;
};

/* On failure, do not modify the caller's output. The seal is not a MAC. */
int reffs_v4_ioerr_receipt_encode(const struct reffs_v4_ioerr_receipt *receipt,
				  uint8_t *out, size_t capacity);
int reffs_v4_ioerr_receipt_decode(const uint8_t *bytes, size_t length,
				  struct reffs_v4_ioerr_receipt *receipt);

#endif
