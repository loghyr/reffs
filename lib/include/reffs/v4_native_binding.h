/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_NATIVE_BINDING_H
#define _REFFS_V4_NATIVE_BINDING_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_inode_codec.h"

struct super_block;

#define REFFS_V4_NATIVE_BINDING_LEN 112U
#define REFFS_V4_NATIVE_BINDING_NAME "v4-native-binding"
#define REFFS_V4_NATIVE_PREPARING 1U
#define REFFS_V4_NATIVE_ENABLED 2U

/* Provisional offline state-root attachment, not a production selector. */
struct reffs_v4_native_binding {
	uint8_t store_id[16]; /* native root backend UUID */
	uint8_t super_id[16]; /* native root UUID */
	uint8_t state_id[16]; /* independently generated state-root UUID */
	uint64_t revision;
	uint16_t phase;
};

/* Offline owner of one held V4 native root. The directory fds pin
 * the inspected paths, and root_dirfd retains the cooperative V2 root
 * lock until close. Never copy a live owner or use it to admit service I/O:
 * older binaries do not honor this lock and production V4 inode loading is
 * not wired. open_store leaves inode unselected; open_empty additionally
 * validates one empty ENABLED inode. Callers must use the held fds for
 * subsequent offline work. */
struct reffs_v4_native_root_owner {
	int backend_dirfd;
	int root_dirfd;
	int state_dirfd;
	struct reffs_v4_native_binding binding;
	struct reffs_v4_inode_record inode;
};

/* Open and validate a complete ENABLED empty root, retaining the checked
 * backend, root and state directories. On refusal *owner is unchanged. */
int reffs_v4_native_root_owner_open_empty(
	const char *backend_path, const char *state_path,
	const char *inode_name, uint64_t inode_no,
	struct reffs_v4_native_root_owner *owner);

/* Hold the native V2 root and a matching ENABLED V4 state binding without
 * selecting an inode. This permits cold inspection of return children even
 * when a selected file is absent or damaged. Refusal leaves *owner unchanged.
 * The ENABLED marker is a disk value, not production admission authority. */
int reffs_v4_native_root_owner_open_store(
	const char *backend_path, const char *state_path,
	struct reffs_v4_native_root_owner *owner);

/* Snapshot path check for a held owner. A match is not a production lifetime
 * proof: subsequent offline operations must continue through the held fds. */
int reffs_v4_native_root_owner_recheck(
	const struct reffs_v4_native_root_owner *owner,
	const char *backend_path, const char *state_path);

/* Offline comparison with a caller-pinned, native local superblock. The
 * caller owns the state-path selection and serializes both objects. This
 * check does not join a live inode or permit V4 grant admission. */
int reffs_v4_native_root_owner_match_superblock(
	const struct reffs_v4_native_root_owner *owner,
	const struct super_block *sb, const char *state_path);

/* Open from the selected backend path, then publish the held owner only if
 * its ENABLED binding matches the caller-pinned superblock and state path.
 * Refusal closes temporary holds and leaves *owner unchanged. Offline only:
 * the caller still owns lifetime and serialization; no grant is admitted. */
int reffs_v4_native_root_owner_open_selected(
	const struct super_block *sb, const char *state_path,
	struct reffs_v4_native_root_owner *owner);

/* Close every held descriptor, releasing the root lock last. */
int reffs_v4_native_root_owner_close(struct reffs_v4_native_root_owner *owner);

int reffs_v4_native_binding_encode(const struct reffs_v4_native_binding *record,
				   uint8_t out[REFFS_V4_NATIVE_BINDING_LEN]);
int reffs_v4_native_binding_decode(const uint8_t *bytes, size_t length,
				   struct reffs_v4_native_binding *record);

/* Read the fixed binding filename under a caller-owned state-directory fd.
 * The separately checked native root must be a complete V2 pair. Refusals
 * leave *record unchanged. A PREPARING phase is data, never I/O admission.
 */
int reffs_v4_native_binding_read_at(const char *backend_path, int state_dirfd,
				    struct reffs_v4_native_binding *record);

/* Offline variants use a caller-held, exclusively locked native sb_1 fd.
 * They check its backend path identity and do not acquire another root lock.
 * The caller retains the lock through the entire operation. */
int reffs_v4_native_binding_read_held_at(const char *backend_path,
					 int root_dirfd, int state_dirfd,
					 struct reffs_v4_native_binding *record);

/* Offline cold inspection of one empty selected V4 root and its native
 * state binding. Both directories and the native root must be externally
 * serialized for the whole call. ENABLED here is a checked disk value, not
 * permission to serve production I/O. Outputs remain unchanged on refusal.
 */
int reffs_v4_native_binding_inspect_empty_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result);
int reffs_v4_native_binding_inspect_empty_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result);

/* Offline snapshot check of the selected state-directory path against the
 * caller-held fd before the empty-root inspection. The final path component
 * must not be a symlink. This does not pin the configured path for a service
 * lifetime or admit production I/O. Refusals leave both outputs unchanged.
 */
int reffs_v4_native_binding_inspect_empty_held_state_at(
	const char *backend_path, int root_dirfd, const char *state_path,
	int state_dirfd, int inode_dirfd, const char *inode_name,
	uint64_t inode_no, struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result);

/* Offline PREPARING-only publication in an externally quiesced, serialized
 * state directory. The V2 native root pair is rechecked before publication.
 * The caller supplies a distinct absent temporary basename. An exact final
 * record may be resynced as a retry; a conflict refuses. *linked reports
 * visibility if a later step fails, not durability or admission. */
int reffs_v4_native_binding_publish_preparing_at(
	const char *backend_path, int state_dirfd, const char *temp_name,
	const struct reffs_v4_native_binding *record, bool *linked);
int reffs_v4_native_binding_publish_preparing_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	const char *temp_name, const struct reffs_v4_native_binding *record,
	bool *linked);

/* Offline, externally serialized PREPARING -> ENABLED transition for an
 * already ENABLED empty inode root. An exact retained temporary file is
 * verified and resynced; a conflicting or damaged one is left untouched. An
 * exact ENABLED retry resyncs the final marker. The caller must own both
 * directories for the entire operation. enabled_visible reports
 * a visible final marker even if a later sync or readback fails; it is not a
 * durability receipt or production I/O permission.
 */
int reffs_v4_native_binding_enable_empty_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no, const char *temp_name,
	const uint8_t expected_state_id[16], bool *enabled_visible);
int reffs_v4_native_binding_enable_empty_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	const char *temp_name, const uint8_t expected_state_id[16],
	bool *enabled_visible);

/* Fault seams used by the synthetic publication fixture. */
int reffs_v4_native_binding_sync_file(int fd);
int reffs_v4_native_binding_sync_directory(int dirfd);
int reffs_v4_native_binding_replace(int dirfd, const char *temporary);

#endif
