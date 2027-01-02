/*
 * SPDX-FileCopyrightText: 2025 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <urcu/list.h>
#include <uuid/uuid.h>

/*
 * UUID_STR_LEN (37 = 8-4-4-4-12 hex + 4 hyphens + NUL) is a libuuid
 * constant on Linux, but Darwin's <uuid/uuid.h> only ships the
 * uuid_string_t typedef and no named length.  Alias here at the one
 * call site rather than via configure.ac CPPFLAGS.
 */
#ifndef UUID_STR_LEN
#define UUID_STR_LEN 37
#endif

#include "reffs/backend.h"
#include "reffs/rcu.h"
#include "reffs/dirent.h"
#include "reffs/filehandle.h"
#include "reffs/fs.h"
#include "reffs/inode.h"
#include "reffs/log.h"
#include "reffs/ns.h"
#include "reffs/root_identity.h"
#include "reffs/v4_native_binding.h"
#include "reffs/evictor.h"
#include "reffs/super_block.h"
#include "reffs/types.h"
#include "reffs/trace/fs.h"

volatile sig_atomic_t reffs_namespace_initialized = 0;
static struct super_block *reffs_root_sb = NULL;
static struct reffs_dirent *reffs_root_de = NULL;
static int reffs_root_identity_dirfd = -1;

/* The ordinary namespace path understands only V1. Refuse an offline V4
 * binding before either backend can create or recover a root namespace.
 * This is a presence guard, not exclusion against a concurrent publisher. */
static int reffs_ns_refuse_v4_binding(const char *state_dir)
{
	struct stat marker;
	int dirfd, ret;

	if (!state_dir || !*state_dir)
		return 0;
	dirfd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dirfd < 0)
		return errno == ENOENT ? 0 : -errno;
	if (!fstatat(dirfd, REFFS_V4_NATIVE_BINDING_NAME, &marker,
		     AT_SYMLINK_NOFOLLOW))
		ret = -EOPNOTSUPP;
	else
		ret = errno == ENOENT ? 0 : -errno;
	if (close(dirfd) && !ret)
		ret = -errno;
	return ret;
}

int reffs_ns_init_with_state(const char *state_dir)
{
	struct inode *inode = NULL;
	uuid_t root_uuid;
	int ret = 0;

	if (reffs_namespace_initialized)
		return -EALREADY;
	ret = reffs_ns_refuse_v4_binding(state_dir);
	if (ret)
		return ret;

	/* Resolve durable identity before creating even the root inode. */
	if (reffs_fs_get_storage_type() == REFFS_STORAGE_POSIX) {
		ret = reffs_root_identity_load_or_create_held(
			reffs_fs_get_backend_path(), state_dir, root_uuid,
			&reffs_root_identity_dirfd);
		if (ret)
			return ret;
	} else {
		uuid_generate(root_uuid);
	}

	reffs_namespace_initialized = 1;

	reffs_backend_init();

	reffs_root_sb = super_block_alloc(1, "/", reffs_fs_get_storage_type(),
					  reffs_fs_get_backend_path());
	if (!reffs_root_sb) {
		ret = -ENOMEM;
		goto out;
	}
	uuid_copy(reffs_root_sb->sb_uuid, root_uuid);

	ret = super_block_dirent_create(reffs_root_sb, NULL,
					reffs_life_action_birth);
	if (ret)
		goto out;

	reffs_root_de = dirent_get(reffs_root_sb->sb_dirent);

	inode = inode_active_get(reffs_root_sb->sb_dirent->rd_inode);
	if (!inode) {
		ret = ENOENT;
		LOG("No root inode on root sb");
		goto out;
	}

	trace_fs_inode(inode, __func__, __LINE__);

	inode->i_uid = REFFS_ID_ROOT_VAL;
	inode->i_gid = REFFS_ID_ROOT_VAL;
	clock_gettime(CLOCK_REALTIME, &inode->i_mtime);
	inode->i_atime = inode->i_mtime;
	inode->i_btime = inode->i_mtime;
	inode->i_ctime = inode->i_mtime;
	inode->i_mode = S_IFDIR | 0777;

	inode->i_size = inode->i_sb->sb_block_size;
	inode->i_used = 1;
	inode->i_nlink = 2;

	inode_active_put(inode);

	evictor_init();

out:
	if (ret)
		reffs_ns_fini();

	return ret;
}

int reffs_ns_init(void)
{
	return reffs_ns_init_with_state(NULL);
}

int reffs_ns_init_proxy_listener(uint32_t listener_id)
{
	struct super_block *sb;
	struct inode *inode;
	int ret;

	if (!reffs_namespace_initialized) {
		LOG("reffs_ns_init_proxy_listener: ns not initialized");
		return -EINVAL;
	}
	if (listener_id == 0) {
		LOG("reffs_ns_init_proxy_listener: listener_id 0 is reserved for the native root sb");
		return -EINVAL;
	}

	sb = super_block_alloc(1, "/", REFFS_STORAGE_RAM, NULL);
	if (!sb)
		return -ENOMEM;

	/*
	 * Stamp the listener id before anyone else can consult
	 * super_block_find_for_listener().  Startup-time init runs on
	 * main's thread with no accept workers yet -- no race.
	 */
	sb->sb_listener_id = listener_id;
	uuid_generate(sb->sb_uuid);

	ret = super_block_dirent_create(sb, NULL, reffs_life_action_birth);
	if (ret) {
		super_block_put(sb);
		return ret;
	}

	inode = inode_active_get(sb->sb_dirent->rd_inode);
	if (!inode) {
		LOG("reffs_ns_init_proxy_listener: no root inode on proxy sb (listener=%u)",
		    listener_id);
		/*
		 * super_block_dirent_create() succeeded, so the dirent tree
		 * must be released before dropping the alloc ref -- else the
		 * sb sits in super_block_list holding dirents that will leak
		 * until shutdown's release_all_fs_dirents() walks it.
		 */
		super_block_release_dirents(sb);
		super_block_put(sb);
		return -ENOENT;
	}

	trace_fs_inode(inode, __func__, __LINE__);

	inode->i_uid = REFFS_ID_ROOT_VAL;
	inode->i_gid = REFFS_ID_ROOT_VAL;
	clock_gettime(CLOCK_REALTIME, &inode->i_mtime);
	inode->i_atime = inode->i_mtime;
	inode->i_btime = inode->i_mtime;
	inode->i_ctime = inode->i_mtime;
	inode->i_mode = S_IFDIR | 0777;
	inode->i_size = inode->i_sb->sb_block_size;
	inode->i_used = 1;
	inode->i_nlink = 2;

	inode_active_put(inode);

	/*
	 * Keep the alloc ref: that single ref pins the sb in
	 * super_block_list.  release_all_fs_dirents() walks the list
	 * and drops it at shutdown, same as the native root sb.
	 */
	return 0;
}

void release_all_fs_dirents(void)
{
	struct super_block *sb, *tmp;
	char uuid_str[UUID_STR_LEN];

	struct cds_list_head *sb_list = super_block_list_head();

	/*
         * Do NOT call rcu_barrier() here.  Evicted inodes may have
         * inode_free_rcu callbacks queued; completing them before the
         * dirent walk would free inode structs while rd_inode still points
         * at them.  release_dirents_recursive uses inode_active_get which
         * reads the urcu_ref inside the struct -- UAF if already freed.
         * Each super_block_release_dirents call ends with super_block_drain
         * + rcu_barrier(), which cleans up after the walk completes.
         */
	cds_list_for_each_entry_safe(sb, tmp, sb_list, sb_link) {
		uuid_unparse(sb->sb_uuid, uuid_str);
		super_block_release_dirents(sb);
		super_block_put(sb);
	}
}

int reffs_ns_fini(void)
{
	if (!reffs_namespace_initialized)
		return -EALREADY;

	/* Stop evictor BEFORE draining superblocks. */
	evictor_fini();

	reffs_namespace_initialized = 0;

	if (reffs_root_sb) {
		/*
		 * release_all_fs_dirents() walks children, then calls
		 * dirent_parent_release + dirent_put on sb->sb_dirent (the
		 * root dirent), then super_block_put() for the sb's initial
		 * urcu_ref.  Do NOT call super_block_dirent_release() after
		 * this -- it would double-release the root dirent.
		 */
		release_all_fs_dirents();
		reffs_root_sb = NULL;
	}

	if (reffs_root_de) {
		/*
		 * reffs_root_de is the dirent_get() ref taken in ns_init.
		 * The dirent itself was already fully released by
		 * release_all_fs_dirents(); just drop our cached ref.
		 */
		dirent_put(reffs_root_de);
		reffs_root_de = NULL;
	}
	if (reffs_root_identity_dirfd >= 0) {
		int dirfd = reffs_root_identity_dirfd;

		reffs_root_identity_dirfd = -1;
		if (close(dirfd))
			return -errno;
	}

	return 0;
}
