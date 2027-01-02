/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_IOERR_BATCH_IO_H
#define _NFS4_V4_IOERR_BATCH_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nfs4/v4_ioerr_batch.h"

/* Caller owns and serializes one V4 directory. max_bytes is an explicit
 * caller policy, not a general NFS request limit. Read verifies every tuple
 * reference before publishing any output. No production MDS caller exists. */
int reffs_v4_ioerr_batch_read_at(
	int dirfd, const char *name, const uint8_t store_id[16],
	const uint8_t super_id[16], const uint8_t file_id[16],
	uint64_t inode_no, size_t max_bytes, struct reffs_v4_ioerr_batch *batch,
	uint8_t *receipt_seals_out, size_t receipt_capacity);

/* Referenced tuple files must exist and sync before final publication. The
 * manifest is never replaced. On post-link error, *linked remains true but
 * does not prove durability. Failed temp files require explicit disposition. */
int reffs_v4_ioerr_batch_publish_at(int dirfd, const char *temp_name,
				    const struct reffs_v4_ioerr_batch *batch,
				    size_t max_bytes, bool *linked);

int reffs_v4_ioerr_batch_sync_file(int fd);
int reffs_v4_ioerr_batch_sync_directory(int dirfd);

#endif
