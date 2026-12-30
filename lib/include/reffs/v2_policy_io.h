/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V2_POLICY_IO_H
#define _REFFS_V2_POLICY_IO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "reffs/v2_policy_codec.h"

/* policy-<super UUID hex>-<generation UUID hex>.rec plus NUL. */
#define REFFS_V2_POLICY_NAME_LEN 77U

int reffs_v2_policy_name(const struct reffs_v2_policy_record *record,
			 char *name, size_t capacity);

/* Offline fixture seam. Caller owns dirfd and serializes mutations. The
 * expected digest is the exact 32-byte codec footer copied into a future
 * durable V2 registry reference. Output remains unchanged on failure. */
int reffs_v2_policy_read_at(int dirfd, const char *name, uint64_t sb_id,
			    const uint8_t super_id[16],
			    const uint8_t generation_id[16],
			    const uint8_t expected_digest[32],
			    struct reffs_v2_policy_record *record);

/* Never replace a final file. On a post-link failure, *linked is true;
 * retain uncertain bytes for explicit recovery. An identical existing final
 * is verified and synced with *linked false. This does not publish a V2
 * registry or authorize any production admission. */
int reffs_v2_policy_publish_at(int dirfd, const char *temp_name,
			       const struct reffs_v2_policy_record *record,
			       bool *linked);

int reffs_v2_policy_sync_file(int fd);
int reffs_v2_policy_sync_directory(int dirfd);

#endif
