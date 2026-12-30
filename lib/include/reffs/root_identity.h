/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef _REFFS_ROOT_IDENTITY_H
#define _REFFS_ROOT_IDENTITY_H

#include <stdint.h>
#include <uuid/uuid.h>

/* Only the native POSIX root calls this, before namespace publication. */
int reffs_root_identity_load_or_create(const char *backend_path,
				       const char *state_dir, uuid_t root_uuid);

/* Native POSIX namespace variant. On success, return the locked directory fd
 * for the entire namespace lifetime; the caller closes it only after all
 * namespace users have joined. Concurrent held open returns -EBUSY. This
 * excludes cooperating builds of this lineage, not older deployed binaries
 * that do not retain the lock. *held_dirfd is unchanged on refusal. */
int reffs_root_identity_load_or_create_held(const char *backend_path,
					    const char *state_dir,
					    uuid_t root_uuid, int *held_dirfd);

/* Read the paired native POSIX root identities without creating or syncing
 * anything. Outputs stay unchanged on refusal. A caller must provide its own
 * service-lifetime exclusion before using this for a V4 migration.
 */
int reffs_root_identity_probe(const char *backend_path, uuid_t backend_uuid,
			      uuid_t root_uuid);

/* Offline, read-only paired format inventory. Accept only exact matching V1
 * or candidate V2 records and publish outputs only after the full pair is
 * checked. This does not select V4, migrate a store, or admit service I/O.
 * The production load_or_create path intentionally remains V1-only. */
int reffs_root_identity_probe_version(const char *backend_path,
				      uuid_t backend_uuid,
				      uuid_t root_uuid,
				      uint32_t *version);

/* Read an exact V2 pair through a caller-owned sb_1 directory fd. The caller
 * must serialize the pair for the entire read; this function does not lock.
 * Outputs stay unchanged on refusal, including an exact V1 pair (-EAGAIN). */
int reffs_root_identity_read_v2_at(int sb_dirfd, uuid_t backend_uuid,
				   uuid_t root_uuid);

/* Offline read-only acquisition of an exact V2 native root pair under a
 * nonblocking exclusive directory lock. The caller keeps *held_dirfd until
 * every owner has joined; outputs remain unchanged on refusal. The lock
 * excludes cooperating code, not older processes that ignore it. This does
 * not sync an uncertain root or authorize service I/O. */
int reffs_root_identity_hold_v2_offline(const char *backend_path,
					  uuid_t backend_uuid,
					  uuid_t root_uuid,
					  int *held_dirfd);

/* Offline inventory of an externally serialized, backend-first V1-to-V2
 * transition. The staged phase is not service admission; the production
 * loader stays V1-only. Refuse all other mixed pairs. Outputs stay unchanged
 * on refusal, and this function never writes or syncs either record. */
enum reffs_root_identity_transition {
	REFFS_ROOT_IDENTITY_V1_PAIR = 1,
	REFFS_ROOT_IDENTITY_BACKEND_V2_ROOT_V1 = 2,
	REFFS_ROOT_IDENTITY_V2_PAIR = 3,
};

int reffs_root_identity_probe_transition(
	const char *backend_path, uuid_t backend_uuid, uuid_t root_uuid,
	enum reffs_root_identity_transition *transition);

/* A read-only candidate for an explicit, externally serialized V1-to-V2
 * transition. The planner never publishes these bytes or admits V4 I/O.
 */
#define REFFS_ROOT_IDENTITY_RECORD_SIZE 44U
struct reffs_root_identity_v2_plan {
	unsigned char backend[REFFS_ROOT_IDENTITY_RECORD_SIZE];
	unsigned char root[REFFS_ROOT_IDENTITY_RECORD_SIZE];
};

int reffs_root_identity_plan_v2(
	const char *backend_path, struct reffs_root_identity_v2_plan *plan);

/* Offline-only publication for a disposable, externally quiesced native
 * POSIX backend. The caller must exclude every service instance for the
 * entire transition. This operation does not admit V4 I/O or migrate inode
 * metadata. It accepts only the exact V1 pair used to make plan, then
 * replaces backend first and root second, syncing after each replacement.
 * Any error after a replacement is an uncertain transition: inspect it with
 * probe_transition and do not blindly retry or roll back. */
int reffs_root_identity_publish_v2_offline(
	const char *backend_path, const struct reffs_root_identity_v2_plan *plan);

/* Internal identity-directory sync boundary; overridden by its fault test. */
int reffs_root_identity_sync_directory(int dirfd);
int reffs_root_identity_sync_v2_file(int fd);
int reffs_root_identity_replace_v2_record(int dirfd,
					  const char *temporary,
					  const char *name);

#endif
