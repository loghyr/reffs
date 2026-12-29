/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_FILEHANDLE_V2_H
#define _REFFS_FILEHANDLE_V2_H

#include <stddef.h>
#include <stdint.h>

/* Experimental byte format. GETFH and PUTFH still use V1. */
#define REFFS_FILEHANDLE_V2_LEN 112U

struct reffs_filehandle_v2 {
	uint8_t store_id[16];
	uint8_t filesystem_id[16];
	uint8_t birth_id[16];
	uint64_t superblock_no;
	uint64_t inode_no;
};

/* Caller-owned bytes. On error, out and *written are unchanged. */
int reffs_filehandle_v2_encode(const struct reffs_filehandle_v2 *handle,
			       uint8_t *out, size_t capacity, size_t *written);

/* On error, *handle is unchanged. This does not resolve an inode. */
int reffs_filehandle_v2_decode(const uint8_t *bytes, size_t length,
			       struct reffs_filehandle_v2 *handle);

#endif
