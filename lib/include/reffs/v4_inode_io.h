/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_INODE_IO_H
#define _REFFS_V4_INODE_IO_H

#include <stdint.h>

#include "reffs/v4_inode_codec.h"

/*
 * Read one experimental V4 inode record from a caller-owned directory.
 * The caller supplies authoritative store/filesystem IDs and inode number;
 * the record supplies the file-birth ID for subsequent joins. No phase is
 * admitted to I/O by this function, and no production backend calls it.
 */
int reffs_v4_inode_read_at(int dirfd, const char *name,
			   const uint8_t store_id[16],
			   const uint8_t super_id[16], uint64_t inode_no,
			   struct reffs_v4_inode_record *record);

#endif
