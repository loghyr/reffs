/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_IOERR_BATCH_H
#define _NFS4_V4_IOERR_BATCH_H

#include <stddef.h>
#include <stdint.h>

/* Experimental syntax only. The local MDS still refuses nonempty reports. */
#define REFFS_V4_IOERR_BATCH_FIXED_LEN 216U
#define REFFS_V4_IOERR_BATCH_NAME_LEN 75U

struct reffs_v4_ioerr_batch {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint64_t inode_no;
	uint64_t grant_serial;
	uint64_t clientid;
	uint8_t client_verifier[8];
	uint8_t stateid[16]; /* complete top-level FILE return stateid */
	uint32_t reclaim;
	uint32_t layout_type;
	uint32_t iomode;
	uint64_t offset;
	uint64_t length;
	uint8_t raw_body_digest[32]; /* caller-computed SHA-256 of lrf_body */
	uint32_t receipt_count;
	const uint8_t *receipt_seals; /* ordered count * 32 bytes */
};

/* The name binds return identity, excluding body digest and tuple count.
 * Failure leaves output untouched. The seal is a corruption check, not a MAC. */
int reffs_v4_ioerr_batch_name(const struct reffs_v4_ioerr_batch *batch,
			      char *name, size_t capacity);
int reffs_v4_ioerr_batch_encode(const struct reffs_v4_ioerr_batch *batch,
				uint8_t *out, size_t capacity, size_t *written);
/* receipt_seals_out is caller-owned with capacity measured in 32-byte
 * entries. On success the record points to it; all outputs stay unchanged on
 * refusal. This decoder does not validate referenced tuple files. */
int reffs_v4_ioerr_batch_decode(const uint8_t *bytes, size_t length,
				struct reffs_v4_ioerr_batch *batch,
				uint8_t *receipt_seals_out,
				size_t receipt_capacity);

#endif
