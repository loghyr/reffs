/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _NFS4_V4_RETURN_DIRECTORY_H
#define _NFS4_V4_RETURN_DIRECTORY_H

#include <stdbool.h>

#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_retained_complete.h"
#include "nfs4/v4_return_scope.h"

/* "return-" + 16 inode hex digits + '-' + 32 birth-ID digits + NUL. */
#define REFFS_V4_RETURN_DIRECTORY_NAME_LEN 57U

/* Offline child of a held retained root. The owner must outlive this fd.
 * This path is a namespace, not a grant or acceptance receipt. */
struct reffs_v4_return_directory {
	int dirfd;
	char name[REFFS_V4_RETURN_DIRECTORY_NAME_LEN];
};

/* Open an existing child, or create and sync one under caller serialization.
 * A newly created child remains visible if a later step fails; in that case
 * *created_visible is true and *directory is unchanged. Existing children
 * are never replaced. This does not admit production issuance or return ACK. */
int reffs_v4_return_directory_open(const struct reffs_v4_retained_owner *owner,
				   const char *backend_path,
				   const char *state_path, bool create,
				   struct reffs_v4_return_directory *directory,
				   bool *created_visible);

/* Compare the held child with its current name under the held state root. */
int reffs_v4_return_directory_recheck(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory);

/* Cold inventory under a held, checked V4 owner and its selected child.
 * The child must contain a durable scope.rec matching that owner's state ID.
 * The caller serializes the child for the full call. All outputs remain
 * unchanged if either path check or record validation refuses the inventory.
 * A successful inventory grants no return ACK or repair authority. */
int reffs_v4_return_directory_inventory(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], bool *accepted_out,
	size_t capacity, size_t *count);

int reffs_v4_return_directory_close(struct reffs_v4_return_directory *directory);

/* Publish the directory's exact V4 owner identity before any grant record.
 * The caller serializes both directories and supplies an absent temporary
 * basename. A visible final record after a later failure is not a durability
 * receipt. This offline helper does not admit service issuance. */
int reffs_v4_return_directory_publish_scope(
	const struct reffs_v4_retained_owner *owner, const char *backend_path,
	const char *state_path,
	const struct reffs_v4_return_directory *directory,
	const char *temp_name, bool *linked);

/* Offline fixture fault seam. Normal definition calls fsync(2). */
int reffs_v4_return_directory_sync_dir(int dirfd);

#endif
