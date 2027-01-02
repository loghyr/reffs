/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_GENERATION_CODEC_H
#define _REFFS_NFS4_V4_GENERATION_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* Experimental Python V4 object format; no production store uses it. */
#define REFFS_V4_GENERATION_HEADER_LEN 132U
#define REFFS_V4_GENERATION_SEAL_LEN 32U
#define REFFS_V4_GENERATION_MAX_PAYLOAD (4U * 1024U * 1024U)
#define REFFS_V4_GENERATION_MAX_LEN             \
	(REFFS_V4_GENERATION_HEADER_LEN + 64U + \
	 REFFS_V4_GENERATION_MAX_PAYLOAD + REFFS_V4_GENERATION_SEAL_LEN)

struct reffs_v4_generation {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint64_t inode_no;
	uint64_t index;
	uint64_t generation_id;
	uint32_t guard_gen;
	uint32_t guard_client;
	uint64_t owner_cohort;
	uint32_t owner_client;
	uint32_t owner_id;
	uint32_t payload_id;
	uint32_t algorithm;
	uint32_t checksum_len;
	uint8_t checksum[64];
	const uint8_t *payload; /* borrowed from bytes, valid while bytes live */
	uint32_t payload_len;
};

/* Encode one experimental V4 object. The supplied checksum must match the
 * canonical stored representation using this record's assigned guard,
 * owner and payload. On refusal, bytes and *length remain unchanged. No
 * production backend selects or publishes this format. */
int reffs_v4_generation_encode(const struct reffs_v4_generation *record,
			       uint8_t *bytes, size_t capacity, size_t *length);

/* Validate the complete object and canonical stored checksum. On failure,
 * leave *result untouched. The caller owns and retains the input bytes. */
int reffs_v4_generation_decode(const uint8_t *bytes, size_t length,
			       struct reffs_v4_generation *result);

#endif
