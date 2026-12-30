/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_RETAINED_COMPLETE_H
#define _REFFS_NFS4_V4_RETAINED_COMPLETE_H

#include "reffs/v4_native_binding.h"
#include "reffs/v4_retained_root_codec.h"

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

#endif
