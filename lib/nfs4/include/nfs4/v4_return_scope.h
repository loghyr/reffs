/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_RETURN_SCOPE_H
#define _NFS4_V4_RETURN_SCOPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REFFS_V4_RETURN_SCOPE_NAME "scope.rec"
#define REFFS_V4_RETURN_SCOPE_LEN 120U

/* Offline per-file return-custody namespace identity. The seal checks
 * corruption, not authenticity. No grant or ACK follows from this record. */
struct reffs_v4_return_scope {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t state_id[16];
	uint8_t file_id[16];
	uint64_t inode_no;
};

int reffs_v4_return_scope_encode(const struct reffs_v4_return_scope *scope,
				 uint8_t out[REFFS_V4_RETURN_SCOPE_LEN]);
int reffs_v4_return_scope_decode(const uint8_t *bytes, size_t length,
				 struct reffs_v4_return_scope *scope);

/* Read a regular, fixed-size marker without following a final symlink.
 * A NULL expected_state_id checks only that the stored state ID is nonzero.
 * Every output remains unchanged on refusal. */
int reffs_v4_return_scope_read_at(int dirfd, const uint8_t store_id[16],
				  const uint8_t super_id[16],
				  const uint8_t *expected_state_id,
				  const uint8_t file_id[16], uint64_t inode_no,
				  struct reffs_v4_return_scope *scope);

/* Offline caller-serialized publication. A final record is never replaced;
 * an exact existing final record is synced as a retry. A post-link failure
 * leaves *linked true and forbids treating visibility as durability. */
int reffs_v4_return_scope_publish_at(int dirfd, const char *temp_name,
				     const struct reffs_v4_return_scope *scope,
				     bool *linked);

int reffs_v4_return_scope_sync_file(int fd);
int reffs_v4_return_scope_sync_directory(int dirfd);

#endif
