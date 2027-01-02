/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_RETAINED_GENERATION_FILE_H
#define _REFFS_NFS4_V4_RETAINED_GENERATION_FILE_H

#include <stdbool.h>

#include "nfs4/v4_retained_generation_codec.h"

#define REFFS_V4_RETAINED_GENERATION_NAME_LEN 44U

int reffs_v4_retained_generation_name(
	const uint8_t generation_id[16],
	char name[REFFS_V4_RETAINED_GENERATION_NAME_LEN]);

/* Offline cold read of one manifest-selected immutable object. The caller
 * owns and serializes the directory; *bytes must be freed on success and
 * result->payload borrows those bytes. Missing referenced objects refuse
 * as damaged roots. Both outputs remain unchanged on refusal. */
int reffs_v4_retained_generation_read_join_at(
	int dirfd, const struct reffs_v4_retained_manifest *manifest,
	uint64_t index, enum reffs_v4_retained_generation_role role,
	uint8_t **bytes, size_t *length,
	struct reffs_v4_retained_generation *result);

/* Offline immutable publication under an externally serialized directory.
 * A caller-supplied absent temp basename is written and synced before a
 * no-replace link and directory sync. Exact final bytes are a sync retry;
 * conflicting bytes refuse. linked reports final-name visibility after a
 * later failure, not durability or production admission. Retained temps
 * after failure require explicit disposition. */
int reffs_v4_retained_generation_publish_at(int dirfd, const char *temp_name,
					    const uint8_t *bytes, size_t length,
					    bool *linked);

int reffs_v4_retained_generation_sync_file(int fd);
int reffs_v4_retained_generation_sync_directory(int dirfd);

#endif
