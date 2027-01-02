/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_ISSUED_LAYOUT_IO_H
#define _NFS4_V4_ISSUED_LAYOUT_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_issued_layout.h"

/* grant-<file birth ID hex>-<grant serial hex>.rec and NUL. */
#define REFFS_V4_ISSUED_LAYOUT_NAME_LEN 60U

int reffs_v4_issued_layout_name(const struct reffs_v4_issued_layout *record,
				char *name, size_t capacity);
/* Derive the same name before loading the complete retained record. */
int reffs_v4_issued_layout_name_for(const uint8_t file_id[16],
				    uint64_t grant_serial, char *name,
				    size_t capacity);

/* Caller owns dirfd, serializes its mutations and owns body_out. All record
 * and body outputs remain unchanged on failure. This is an offline fixture
 * seam, not a production MDS grant/recovery path. */
int reffs_v4_issued_layout_read_at(int dirfd, const char *name,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   uint64_t grant_serial,
				   struct reffs_v4_issued_layout *record,
				   uint8_t *body_out, size_t body_capacity);

/* Never replace a final file. On a post-link error, *linked remains true;
 * the caller must not infer durability from it. On success with *linked false,
 * identical existing bytes were verified and synced. Temporary bytes left by
 * a failure require explicit disposition. */
int reffs_v4_issued_layout_publish_at(
	int dirfd, const char *temp_name,
	const struct reffs_v4_issued_layout *record, bool *linked);

/* Read one file birth identity's grant set in increasing serial order.
 * body_slots has capacity * MAX_BODY bytes; each result body points into its
 * corresponding fixed-size caller-owned slot. Matching corrupt records and
 * insufficient capacity refuse the entire set with outputs untouched.
 * Temporary names and other file identities are not selected. */
int reffs_v4_issued_layout_scan_at(int dirfd, const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   struct reffs_v4_issued_layout *out,
				   size_t capacity, uint8_t *body_slots,
				   size_t body_bytes, size_t *count);

/* Offline fault seams; normal definitions call fsync(2). */
int reffs_v4_issued_layout_sync_file(int fd);
int reffs_v4_issued_layout_sync_directory(int dirfd);

#endif
