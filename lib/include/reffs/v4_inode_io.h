/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_INODE_IO_H
#define _REFFS_V4_INODE_IO_H

#include <stdbool.h>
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

/*
 * Read-only experimental join of a V2 handle to a cold V4 inode. The caller
 * owns and serializes dirfd and supplies trusted root IDs and superblock
 * number; the handle's unkeyed digest is not authority. A matching phase is
 * returned as data, never an I/O admission decision. On refusal, *record is
 * unchanged. No production GETFH/PUTFH path calls this helper.
 */
int reffs_v4_inode_resolve_handle_at(int dirfd, const uint8_t *handle_bytes,
				     size_t handle_len,
				     const uint8_t store_id[16],
				     const uint8_t super_id[16],
				     uint64_t superblock_no,
				     struct reffs_v4_inode_record *record);

/*
 * Publish only a PREPARING record in a caller-owned, serialized directory.
 * `temp_name` and `final_name` must be distinct, absent basenames. On a
 * failure after linkat, *linked is true: the final name may be visible but
 * its durability is uncertain, and the caller must cold-read/adjudicate.
 * This helper deliberately cannot publish ENABLED or replace V1 metadata.
 */
int reffs_v4_inode_publish_preparing_at(
	int dirfd, const char *temp_name, const char *final_name,
	const struct reffs_v4_inode_record *record, bool *linked);

/* Offline retry of a retained exact PREPARING temp. Revalidate the complete
 * record, sync that same file, and link it under an absent final name. The
 * caller serializes the directory and separately validates source identity.
 * *linked reports post-link visibility even if later steps fail. */
int reffs_v4_inode_resume_preparing_at(
	int dirfd, const char *temp_name, const char *final_name,
	const struct reffs_v4_inode_record *record, bool *linked);

/* Offline only: validate a complete empty candidate retained root before
 * replacing PREPARING with the next-revision ENABLED inode. The caller must
 * serialize all directory users and establish external root ownership.
 * *renamed reports visibility after a post-rename failure, never durability
 * or I/O admission. A retained temporary file needs explicit disposition. */
int reffs_v4_inode_enable_empty_at(int dirfd, const char *temp_name,
				   const char *inode_name,
				   const uint8_t store_id[16],
				   const uint8_t super_id[16],
				   uint64_t inode_no, uint32_t max_rows,
				   bool *renamed);

#endif
