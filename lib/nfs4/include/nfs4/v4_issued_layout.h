/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_ISSUED_LAYOUT_H
#define _NFS4_V4_ISSUED_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

/* Experimental syntax only. No production LAYOUTGET path selects it. */
#define REFFS_V4_ISSUED_LAYOUT_MAX_BODY 8192U
#define REFFS_V4_ISSUED_LAYOUT_HEADER_LEN 176U
#define REFFS_V4_ISSUED_LAYOUT_MAX_LEN \
	(REFFS_V4_ISSUED_LAYOUT_HEADER_LEN + REFFS_V4_ISSUED_LAYOUT_MAX_BODY)

struct reffs_v4_issued_layout {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint64_t inode_no;
	uint64_t grant_serial;
	uint64_t clientid;
	uint8_t client_verifier[8];
	uint8_t stateid[16]; /* exact 16 wire bytes, including seqid */
	uint64_t offset;
	uint64_t length;
	uint32_t iomode;
	uint32_t encoding;
	const uint8_t *body; /* exact encoded ffv2_layout4, caller-owned */
	uint32_t body_len;
};

/* On failure, leave output bytes, length, and record unchanged. The seal is
 * a corruption check, not authentication. A successful decode points record's
 * body at caller-owned body_out. */
int reffs_v4_issued_layout_encode(const struct reffs_v4_issued_layout *record,
				  uint8_t *out, size_t capacity,
				  size_t *written);
int reffs_v4_issued_layout_decode(const uint8_t *bytes, size_t length,
				  struct reffs_v4_issued_layout *record,
				  uint8_t *body_out, size_t body_capacity);

#endif
