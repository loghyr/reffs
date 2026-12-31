/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_PROBE_H
#define _REFFS_V4_ROCKSDB_PROBE_H

#include <stdint.h>

#include "reffs/v4_rocksdb_binding.h"
#include "reffs/v4_rocksdb_birth.h"

/* Candidate names for disposable offline V4 namespace fixtures only. */
#define REFFS_V4_ROCKSDB_NS_FAMILY "v4-namespace-binding-1"
#define REFFS_V4_ROCKSDB_NS_KEY "binding"
#define REFFS_V4_ROCKSDB_SB_FAMILY "v4-superblock-binding-1"
#define REFFS_V4_ROCKSDB_SB_KEY "binding"

/* Open an existing namespace DB with all expected families, with both
 * creation options disabled. Read exactly one raw binding value. Refusal
 * leaves output unchanged. This path-based probe neither pins the caller's
 * state directory nor proves no physical DB-file changes; use only under
 * external quiescence on a disposable copy. It never admits service I/O. */
int reffs_v4_rocksdb_namespace_probe_offline(
	const char *state_dir,
	uint8_t out[REFFS_V4_ROCKSDB_BINDING_LEN]);

/* Analogous disposable per-SB probe. It does not create sb_<id> or open a
 * service backend. The caller must externally hold the directory and DB
 * identity stable, and validate the returned bytes before any use. */
int reffs_v4_rocksdb_sb_probe_offline(
	const char *backend_path, uint64_t sb_id,
	uint8_t out[REFFS_V4_ROCKSDB_SB_BINDING_LEN]);

/* Read one candidate birth value from the same exact existing per-SB family
 * set. The caller must decode and join it to a separately validated SB and
 * expected inode identity. No production backend or admission is touched. */
int reffs_v4_rocksdb_birth_probe_offline(
	const char *backend_path, uint64_t sb_id, uint64_t inode_no,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_LEN]);

#endif
