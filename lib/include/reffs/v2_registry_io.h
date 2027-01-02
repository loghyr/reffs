/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V2_REGISTRY_IO_H
#define _REFFS_V2_REGISTRY_IO_H

#include <stdbool.h>

#include "reffs/v2_registry_codec.h"

/* Offline cold-file reader for a caller-owned and externally serialized
 * synthetic directory. It reads only superblocks.registry, verifies exact
 * bounded bytes and the full policy join, then publishes caller outputs.
 * No production loader or V4 admission path calls this helper. */
int reffs_v2_registry_read_join_at(
	int dirfd, struct sb_registry_entry *entries_out,
	struct reffs_v2_registry_policy_ref *refs_out, size_t capacity,
	uint32_t *count_out, uint32_t *next_id_out);

/* Synthetic-only transition fixture. The caller supplies an exact digest of
 * a previously vetted V1 file and exclusively owns the directory. The helper
 * requires identical native fields and next-ID counter, verifies all V2
 * policy references, writes a unique temporary file, syncs and reads it back,
 * replaces V1, syncs the directory and cold-checks exact V2 bytes and policy
 * references. *replaced records rename visibility on later failure, not
 * durability. No production registry path calls this helper. */
int reffs_v2_registry_publish_fixture_at(int dirfd, const char *temp_name,
					 const uint8_t expected_v1_digest[32],
					 const uint8_t *candidate,
					 size_t length, bool *replaced);

int reffs_v2_registry_marker_sync_file(int fd);
int reffs_v2_registry_marker_sync_directory(int dirfd);
int reffs_v2_registry_marker_replace(int dirfd, const char *temp_name);

#endif
