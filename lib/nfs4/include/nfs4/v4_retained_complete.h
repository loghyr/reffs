/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_RETAINED_COMPLETE_H
#define _REFFS_NFS4_V4_RETAINED_COMPLETE_H

#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_native_binding.h"
#include "reffs/v4_retained_root_codec.h"

/* Offline owner of a fully checked selected retained root. The native owner
 * holds the V2 root lock and exact backend/state directories until close.
 * The manifest is caller-owned through this object. Neither this handle nor
 * an ENABLED disk marker admits production I/O. */
struct reffs_v4_retained_owner {
	struct reffs_v4_native_root_owner native;
	struct reffs_v4_retained_manifest *manifest;
};

/* Open a complete root under the held native lock. All referenced generation
 * objects must validate before *owner changes. The state directory is the
 * inode/manifest/object directory for this provisional offline layout. */
int reffs_v4_retained_owner_open(
	const char *backend_path, const char *state_path,
	const char *inode_name, uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_retained_owner *owner);

/* Release the manifest and all held descriptors, root lock last. */
int reffs_v4_retained_owner_close(struct reffs_v4_retained_owner *owner);

/* Read-only cold inspection of one selected provisional V4 root and every
 * referenced immutable generation. The caller externally serializes and
 * retains both directories for the entire call. The returned manifest is
 * caller-owned; all other outputs are values. Refusal leaves every output
 * unchanged. This neither publishes ENABLED nor admits production I/O. */
int reffs_v4_retained_complete_inspect_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

/* Offline variant using a caller-held exclusive native V2 root descriptor.
 * The caller retains that root and both state directories through the call.
 * It does not admit production I/O. */
int reffs_v4_retained_complete_inspect_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	uint32_t max_rows, struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

/* The caller supplies a trusted inode basename and expected superblock
 * number. A V2 handle is only a lookup key; its unkeyed digest is not
 * admission authority. The complete root and the handle's identities,
 * including the birth UUID, must both validate. On any refusal, all
 * outputs remain unchanged. No production GETFH/PUTFH path calls this. */
int reffs_v4_retained_complete_resolve_handle_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, const uint8_t *handle_bytes, size_t handle_len,
	uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

int reffs_v4_retained_complete_resolve_handle_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, const uint8_t *handle_bytes,
	size_t handle_len, uint64_t superblock_no, uint32_t max_rows,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result,
	struct reffs_v4_retained_manifest **manifest_result);

#endif
