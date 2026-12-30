/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V2_REGISTRY_IO_H
#define _REFFS_V2_REGISTRY_IO_H

#include "reffs/v2_registry_codec.h"

/* Offline cold-file reader for a caller-owned and externally serialized
 * synthetic directory. It reads only superblocks.registry, verifies exact
 * bounded bytes and the full policy join, then publishes caller outputs.
 * No production loader or V4 admission path calls this helper. */
int reffs_v2_registry_read_join_at(
	int dirfd, struct sb_registry_entry *entries_out,
	struct reffs_v2_registry_policy_ref *refs_out,
	size_t capacity, uint32_t *count_out, uint32_t *next_id_out);

#endif
