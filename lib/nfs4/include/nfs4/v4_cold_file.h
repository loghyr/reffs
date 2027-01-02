/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_COLD_FILE_H
#define _REFFS_NFS4_V4_COLD_FILE_H

#include <stdbool.h>

#include "nfs4/v4_cold_select.h"

/* Provider for the experimental obj-<sha256> filename used by private
 * fixtures. Caller owns and serializes the directory descriptor; this
 * provider does not select a production root. */
struct reffs_v4_cold_file_context {
	int dirfd;
};

/* Read one raw experimental manifest slot under a caller-owned directory.
 * A missing name returns -ENOENT; the caller decides whether that means an
 * absent slot. On success, release bytes with reffs_v4_cold_file_release().
 * Failure leaves *bytes and *length unchanged. */
int reffs_v4_cold_file_read_slot_at(int dirfd, const char *name,
				    const uint8_t **bytes, size_t *length);

/* Compose the experimental cold readers under one caller-owned, serialized
 * directory. The two slot names and inode name must be distinct. Only a
 * missing slot (-ENOENT) denotes absence; missing all slots or an object
 * beneath an ENABLED inode returns -EBADMSG. A missing inode retains
 * -ENOENT. The caller owns *result on success. All outputs stay unchanged on
 * refusal. This is not a production root admission interface. */
int reffs_v4_cold_file_join_at(int dirfd, const char *inode_name,
			       const char *slot_name0, const char *slot_name1,
			       const uint8_t store_id[16],
			       const uint8_t super_id[16], uint64_t inode_no,
			       struct reffs_v4_inode_record *inode_result,
			       struct reffs_v4_manifest **result,
			       unsigned int *selected_slot);

/* Read-only validation of a PREPARING inode and all present root slots.
 * This is not an admission decision or an ENABLED publication. The caller
 * owns and serializes the directory; outputs stay unchanged on refusal. */
int reffs_v4_cold_file_validate_preparing_at(
	int dirfd, const char *inode_name, const char *slot_name0,
	const char *slot_name1, const uint8_t store_id[16],
	const uint8_t super_id[16], uint64_t inode_no,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_manifest **result, unsigned int *selected_slot);

int reffs_v4_cold_file_fetch(void *context, uint64_t index,
			     uint64_t generation_id, const uint8_t digest[32],
			     const uint8_t **bytes, size_t *length);
void reffs_v4_cold_file_release(void *context, const uint8_t *bytes,
				size_t length);

/* Publish already validated generation bytes at their SHA-256 object name.
 * Existing identical bytes are verified and synced; a differing final file
 * refuses. *linked is true once a new final name is visible, even if a later
 * unlink or directory sync fails. On error digest_out stays unchanged and a
 * temporary file may remain for explicit disposition. This is offline only. */
int reffs_v4_cold_file_publish_generation_at(int dirfd, const char *temp_name,
					     const uint8_t *bytes,
					     size_t length,
					     uint8_t digest_out[32],
					     bool *linked);

/* Offline fault seams; normal definitions call fsync(2). */
int reffs_v4_generation_sync_file(int fd);
int reffs_v4_generation_sync_directory(int dirfd);

/* Publish one initial, immutable V4 manifest slot after syntax validation.
 * The caller must cold-validate its roots before any later ENABLED decision.
 * This does not replace an existing slot or implement subsequent updates.
 * *linked reports final-name visibility after a post-link failure; retained
 * temp names require caller disposition. */
int reffs_v4_cold_file_publish_initial_slot_at(int dirfd, const char *temp_name,
					       const char *final_name,
					       const uint8_t *bytes,
					       size_t length, bool *linked);

/* Offline fault seams; normal definitions call fsync(2). */
int reffs_v4_slot_sync_file(int fd);
int reffs_v4_slot_sync_directory(int dirfd);

#endif
