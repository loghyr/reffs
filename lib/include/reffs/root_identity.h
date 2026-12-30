/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef _REFFS_ROOT_IDENTITY_H
#define _REFFS_ROOT_IDENTITY_H

#include <uuid/uuid.h>

/* Only the native POSIX root calls this, before namespace publication. */
int reffs_root_identity_load_or_create(const char *backend_path,
				       const char *state_dir, uuid_t root_uuid);

/* Read the paired native POSIX root identities without creating or syncing
 * anything. Outputs stay unchanged on refusal. A caller must provide its own
 * service-lifetime exclusion before using this for a V4 migration.
 */
int reffs_root_identity_probe(const char *backend_path, uuid_t backend_uuid,
			      uuid_t root_uuid);

/* Internal identity-directory sync boundary; overridden by its fault test. */
int reffs_root_identity_sync_directory(int dirfd);

#endif
