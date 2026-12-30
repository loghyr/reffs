/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_INODE_LEGACY_H
#define _REFFS_V4_INODE_LEGACY_H

#include <stdbool.h>
#include <stdint.h>

#include "reffs/v4_inode_codec.h"

/* Read-only preview of this host ABI's exact V1 POSIX regular-file metadata.
 * The caller owns and serializes the superblock directory and supplies
 * authoritative identities, including a newly allocated file-birth UUID.
 * This neither writes a V4 record nor authorizes migration or I/O. On
 * refusal, *result remains unchanged. */
int reffs_v4_inode_legacy_preview_at(int sb_dirfd, uint64_t inode_no,
				     const uint8_t store_id[16],
				     const uint8_t super_id[16],
				     const uint8_t file_id[16],
				     struct reffs_v4_inode_record *result);

/* Offline read-only variant for the native sb_1 directory of an exact V2
 * root pair. The caller owns and externally serializes the backend, and
 * supplies a separately allocated file-birth UUID. No service admission. */
int reffs_v4_inode_legacy_preview_bound_at(
	const char *backend_path, int sb_dirfd, uint64_t inode_no,
	const uint8_t file_id[16], struct reffs_v4_inode_record *result);

/* Offline read-only restart check against a staged PREPARING inode. The
 * source and staging directories require external serialization. */
int reffs_v4_inode_legacy_match_preparing_at(
	const char *backend_path, int sb_dirfd, int staged_dirfd,
	const char *staged_name, uint64_t inode_no,
	struct reffs_v4_inode_record *result);

/* Offline-only stage of one exact V1 source in a separate candidate V4
 * directory. Requires external exclusion of all service instances and
 * writers. An existing exact PREPARING record is reused; a stale record or
 * retained temporary file refuses. *linked reports new final-name visibility,
 * including uncertain post-link errors, not admission or durability. */
int reffs_v4_inode_legacy_stage_at(const char *backend_path, int sb_dirfd,
				   int staged_dirfd, uint64_t inode_no,
				   struct reffs_v4_inode_record *result,
				   bool *linked);

#endif
