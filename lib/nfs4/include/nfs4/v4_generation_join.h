/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_GENERATION_JOIN_H
#define _REFFS_NFS4_V4_GENERATION_JOIN_H

#include "nfs4/v4_generation_codec.h"
#include "reffs/v4_manifest_codec.h"

enum reffs_v4_generation_role {
	REFFS_V4_COMMITTED,
	REFFS_V4_PRIVATE,
	REFFS_V4_PREDECESSOR,
};

/* Cold-check one reference in a previously decoded manifest against a full
 * generation object. This does not select a manifest slot or admit I/O.
 * On refusal, *result is unchanged; successful payload borrows object_bytes. */
int reffs_v4_generation_join(const struct reffs_v4_manifest *manifest,
			     uint64_t index, enum reffs_v4_generation_role role,
			     const uint8_t *object_bytes, size_t object_length,
			     struct reffs_v4_generation *result);

#endif
