/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_FILEHANDLE_CODEC_H
#define _REFFS_V4_FILEHANDLE_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* Offline candidate only. The current production filehandle stays V1. */
#define REFFS_V4_FILEHANDLE_LEN 64U

struct reffs_v4_filehandle {
	uint8_t filesystem_id[16]; /* durable SB UUID */
	uint8_t file_id[16]; /* immutable inode-birth UUID */
	uint64_t sb_id; /* lookup key; not identity by itself */
	uint64_t inode_no; /* lookup key; not identity by itself */
};

/* Fixed 64-byte network-order candidate within DSTORE_MAX_FH. On refusal,
 * output remains unchanged. This is a format check, not authentication or
 * permission to resolve a production filehandle. */
int reffs_v4_filehandle_encode(const struct reffs_v4_filehandle *record,
			       uint8_t out[REFFS_V4_FILEHANDLE_LEN]);
int reffs_v4_filehandle_decode(const uint8_t *bytes, size_t length,
			       struct reffs_v4_filehandle *record);

#endif
