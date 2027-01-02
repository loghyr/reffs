/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_IOERR_RECEIPT_IO_H
#define _NFS4_V4_IOERR_RECEIPT_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_ioerr_receipt.h"

/* "ioerr-" + lowercase seal hex + ".rec" + NUL. */
#define REFFS_V4_IOERR_RECEIPT_NAME_LEN 75U

int reffs_v4_ioerr_receipt_name(const struct reffs_v4_ioerr_receipt *receipt,
				char *name, size_t capacity);
int reffs_v4_ioerr_receipt_name_from_seal(const uint8_t seal[32], char *name,
					  size_t capacity);

/* Caller owns dirfd and serializes all mutations in that directory. */
int reffs_v4_ioerr_receipt_read_at(int dirfd, const char *name,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   struct reffs_v4_ioerr_receipt *receipt);

/* Never replace a final file. On post-link failure, *linked remains true. */
int reffs_v4_ioerr_receipt_publish_at(
	int dirfd, const char *temp_name,
	const struct reffs_v4_ioerr_receipt *receipt, bool *linked);

/* Publish the complete verified set only after a clean directory scan. */
int reffs_v4_ioerr_receipt_scan_at(int dirfd, const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   const uint8_t file_id[16], uint64_t inode_no,
				   struct reffs_v4_ioerr_receipt *out,
				   size_t capacity, size_t *count);

/* Offline fault-control seams; normal definitions call fsync(2). */
int reffs_v4_ioerr_receipt_sync_file(int fd);
int reffs_v4_ioerr_receipt_sync_directory(int dirfd);

#endif
