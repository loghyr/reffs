/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_MANIFEST_CODEC_H
#define _REFFS_V4_MANIFEST_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* Experimental Python V4 model format, not production root admission. */
#define REFFS_V4_MANIFEST_MAX_ENTRIES 1024U
#define REFFS_V4_MANIFEST_MAX_CHUNKS 1048576U
#define REFFS_V4_MANIFEST_HEADER_LEN 96U
#define REFFS_V4_MANIFEST_ENTRY_LEN 128U
#define REFFS_V4_MANIFEST_SEAL_LEN 32U
#define REFFS_V4_MANIFEST_MAX_LEN                                      \
	(REFFS_V4_MANIFEST_HEADER_LEN +                                \
	 REFFS_V4_MANIFEST_MAX_ENTRIES * REFFS_V4_MANIFEST_ENTRY_LEN + \
	 REFFS_V4_MANIFEST_SEAL_LEN)

struct reffs_v4_manifest_ref {
	uint64_t generation_id;
	uint8_t digest[32];
};

struct reffs_v4_manifest_entry {
	uint64_t index;
	struct reffs_v4_manifest_ref committed;
	struct reffs_v4_manifest_ref private_ref;
	struct reffs_v4_manifest_ref predecessor;
};

struct reffs_v4_manifest {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16];
	uint64_t inode_no;
	uint64_t sequence;
	uint64_t high_water; /* chunk-index EOF, not logical byte size */
	uint32_t count;
	struct reffs_v4_manifest_entry entries[];
};

/* Encode one experimental V4 root manifest without publishing it. The
 * caller owns a fully allocated count-entry record. On refusal, bytes and
 * *length remain unchanged. Production backend selection is separate. */
int reffs_v4_manifest_encode(const struct reffs_v4_manifest *manifest,
			     uint8_t *bytes, size_t capacity, size_t *length);

/* On refusal, leave *result untouched. The caller frees a successful result. */
int reffs_v4_manifest_decode(const uint8_t *bytes, size_t length,
			     struct reffs_v4_manifest **result);
void reffs_v4_manifest_free(struct reffs_v4_manifest *manifest);

#endif
