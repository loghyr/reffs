/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <limits.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <dirent.h>

#include "reffs/backend.h"
#include "reffs/super_block.h"
#include "reffs/dirent.h"
#include "reffs/inode.h"
#include "reffs/layout_segment.h"
#include "reffs/data_block.h"
#include "reffs/log.h"
#include "reffs/posix_shims.h"
#include "reffs/trace/fs.h"

struct posix_sb_private {
	char *sb_dir;
};

static int posix_sb_alloc(struct super_block *sb, const char *backend_path)
{
	struct posix_sb_private *priv = calloc(1, sizeof(*priv));
	if (!priv)
		return -ENOMEM;

	char sb_dir[PATH_MAX];
	snprintf(sb_dir, sizeof(sb_dir), "%s/sb_%" PRIu64, backend_path,
		 sb->sb_id);
	if (mkdir(sb_dir, 0755) < 0 && errno != EEXIST) {
		int err = errno;
		LOG("mkdir %s failed: %s", sb_dir, strerror(err));
		free(priv);
		return -err;
	}
	priv->sb_dir = strdup(sb_dir);
	if (!priv->sb_dir) {
		free(priv);
		return -ENOMEM;
	}

	struct statvfs sv;
	if (statvfs(backend_path, &sv) == 0) {
		sb->sb_block_size = sv.f_bsize;
		sb->sb_bytes_max = (size_t)sv.f_blocks * sv.f_frsize;
		sb->sb_inodes_max = sv.f_files;
	} else {
		sb->sb_block_size = 4096;
	}

	sb->sb_storage_private = priv;
	return 0;
}

static void posix_sb_free(struct super_block *sb)
{
	struct posix_sb_private *priv = sb->sb_storage_private;
	if (priv) {
		free(priv->sb_dir);
		free(priv);
		sb->sb_storage_private = NULL;
	}
}

static int posix_inode_meta_sync(struct inode *inode, bool *renamed)
{
	if (renamed)
		*renamed = false;
	struct super_block *sb = inode->i_sb;
	struct posix_sb_private *sb_priv = sb->sb_storage_private;
	if (!sb_priv)
		return -EINVAL;

	char path[PATH_MAX];
	char tmp_path[PATH_MAX];
	int n = snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".meta",
			 sb_priv->sb_dir, inode->i_ino);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	/*
	 * Include the thread ID in the tmp filename to avoid races when
	 * multiple threads concurrently sync the same inode.  Each thread
	 * gets its own tmp file; the final rename() is atomic and the last
	 * writer wins (all contain the same inode snapshot so that is fine).
	 */
	n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%lu", path,
		     (unsigned long)pthread_self());
	if (n < 0 || (size_t)n >= sizeof(tmp_path))
		return -ENAMETOOLONG;

	trace_fs_inode(inode, __func__, __LINE__);

	struct {
		struct reffs_disk_header hdr;
		struct inode_disk id;
	} meta;

	meta.hdr.rdh_magic = REFFS_DISK_MAGIC_META;
	meta.hdr.rdh_version = REFFS_DISK_VERSION_1;

	meta.id.id_uid = inode->i_uid;
	meta.id.id_gid = inode->i_gid;
	meta.id.id_nlink = inode->i_nlink;
	meta.id.id_mode = inode->i_mode;
	meta.id.id_size = inode->i_size;
	meta.id.id_atime = inode->i_atime;
	meta.id.id_ctime = inode->i_ctime;
	meta.id.id_mtime = inode->i_mtime;
	meta.id.id_btime = inode->i_btime;
	meta.id.id_changeid =
		atomic_load_explicit(&inode->i_changeid, memory_order_relaxed);
	meta.id.id_attr_flags = inode->i_attr_flags;
	meta.id.id_parent_ino = inode->i_parent_ino;
	meta.id.id_dev_major = inode->i_dev_major;
	meta.id.id_dev_minor = inode->i_dev_minor;
	meta.id.id_sec_label_lfs = inode->i_sec_label_lfs;
	meta.id.id_sec_label_pi = inode->i_sec_label_pi;
	uint16_t sync_label_len =
		(inode->i_sec_label_len > REFFS_SEC_LABEL_MAX) ?
			REFFS_SEC_LABEL_MAX :
			inode->i_sec_label_len;
	meta.id.id_sec_label_len = sync_label_len;
	if (sync_label_len > 0)
		memcpy(meta.id.id_sec_label, inode->i_sec_label,
		       sync_label_len);

	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	int ret = 0;

	if (fd < 0)
		return -errno;
	size_t done = 0;
	while (done < sizeof(meta)) {
		ssize_t wrote = write(fd, (const char *)&meta + done,
				      sizeof(meta) - done);
		if (wrote > 0) {
			done += (size_t)wrote;
			continue;
		}
		if (wrote < 0 && errno == EINTR)
			continue;
		ret = wrote == 0 ? -EIO : -errno;
		goto out_file;
	}
	do {
		ret = reffs_fdatasync(fd);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		ret = -errno;
		goto out_file;
	}
	if (close(fd) < 0) {
		ret = -errno;
		goto out_unlink;
	}
	if (rename(tmp_path, path) < 0) {
		ret = -errno;
		goto out_unlink;
	}
	if (renamed)
		*renamed = true;
	fd = open(sb_priv->sb_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = fsync(fd) == 0 ? 0 : -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	/* Persist a newly created sb_<id> directory name as well. */
	char parent[PATH_MAX];

	if (strlen(sb_priv->sb_dir) >= sizeof(parent))
		return -ENAMETOOLONG;
	strcpy(parent, sb_priv->sb_dir);
	char *slash = strrchr(parent, '/');

	if (!slash)
		return -EINVAL;
	if (slash == parent)
		slash[1] = '\0';
	else
		*slash = '\0';
	fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = fsync(fd) == 0 ? 0 : -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;

out_file:
	if (close(fd) < 0 && !ret)
		ret = -errno;
out_unlink:
	unlink(tmp_path);
	return ret;
}

static int posix_layout_write_full(int fd, const void *data, size_t length)
{
	const char *bytes = data;
	size_t done = 0;

	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n == 0 ? -EIO : -errno;
	}
	return 0;
}

static int posix_layout_sync_checked(struct inode *inode, bool *renamed)
{
	struct layout_segments *lss = inode->i_layout_segments;
	struct posix_sb_private *sb_priv = inode->i_sb->sb_storage_private;
	char path[PATH_MAX], tmp_path[PATH_MAX];
	uint64_t gen_snapshot;
	struct reffs_disk_header hdr = {
		.rdh_magic = REFFS_DISK_MAGIC_LAY,
		.rdh_version = REFFS_DISK_VERSION_1,
	};
	int fd, ret, n, format;

	if (renamed)
		*renamed = false;
	if (!lss || !lss->lss_count)
		return 0;
	format = layout_segments_disk_format(lss);
	if (format < 0)
		return format;
	hdr.rdh_version = (uint32_t)format;
	if (!sb_priv)
		return -EINVAL;
	n = snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".layouts",
		     sb_priv->sb_dir, inode->i_ino);
	if (n < 0 || (size_t)n >= sizeof(path))
		return -ENAMETOOLONG;
	n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%lu", path,
		     (unsigned long)pthread_self());
	if (n < 0 || (size_t)n >= sizeof(tmp_path))
		return -ENAMETOOLONG;
	fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -errno;

	ret = posix_layout_write_full(fd, &hdr, sizeof(hdr));
	if (ret)
		goto out_file;
	ret = posix_layout_write_full(fd, &lss->lss_count,
				      sizeof(lss->lss_count));
	if (ret)
		goto out_file;
	gen_snapshot =
		atomic_load_explicit(&lss->lss_gen, memory_order_relaxed);
	ret = posix_layout_write_full(fd, &gen_snapshot, sizeof(gen_snapshot));
	if (ret)
		goto out_file;

	for (uint32_t s = 0; s < lss->lss_count; s++) {
		struct layout_segment *seg = &lss->lss_segs[s];
		struct layout_segment_disk lsd = {
			.ls_offset = seg->ls_offset,
			.ls_length = seg->ls_length,
			.ls_stripe_unit = seg->ls_stripe_unit,
			.ls_k = seg->ls_k,
			.ls_m = seg->ls_m,
			.ls_nfiles = seg->ls_nfiles,
			.ls_layout_type = seg->ls_layout_type,
			.ls_checksum_algorithm = seg->ls_checksum_algorithm,
		};

		if (seg->ls_nfiles > LAYOUT_SEG_MAX_FILES ||
		    (seg->ls_nfiles && !seg->ls_files)) {
			ret = -EINVAL;
			goto out_file;
		}
		ret = posix_layout_write_full(fd, &lsd, sizeof(lsd));
		if (ret)
			goto out_file;
		if (format == REFFS_DISK_VERSION_2) {
			ret = posix_layout_write_full(fd,
						      &seg->ls_encoding_type,
						      LAYOUT_SEG_V2_TAG_SIZE);
			if (ret)
				goto out_file;
		}
		for (uint32_t f = 0; f < seg->ls_nfiles; f++) {
			struct layout_data_file *ldf = &seg->ls_files[f];
			struct layout_data_file_disk ldfd = {
				.ldf_dstore_id = ldf->ldf_dstore_id,
				.ldf_fh_len = ldf->ldf_fh_len,
				.ldf_size = ldf->ldf_size,
				.ldf_atime = ldf->ldf_atime,
				.ldf_mtime = ldf->ldf_mtime,
				.ldf_ctime = ldf->ldf_ctime,
				.ldf_uid = ldf->ldf_uid,
				.ldf_gid = ldf->ldf_gid,
				.ldf_mode = ldf->ldf_mode,
				.ldf_flags = ldf->ldf_flags,
			};

			if (ldf->ldf_fh_len > LAYOUT_SEG_MAX_FH) {
				ret = -EINVAL;
				goto out_file;
			}
			memcpy(ldfd.ldf_fh, ldf->ldf_fh, ldf->ldf_fh_len);
			ret = posix_layout_write_full(fd, &ldfd, sizeof(ldfd));
			if (ret)
				goto out_file;
		}
	}
	do {
		ret = reffs_fdatasync(fd);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		ret = -errno;
		goto out_file;
	}
	if (close(fd) < 0) {
		ret = -errno;
		goto out_unlink;
	}
	if (rename(tmp_path, path) < 0) {
		ret = -errno;
		goto out_unlink;
	}
	atomic_store_explicit(&lss->lss_disk_version, (uint32_t)format,
			      memory_order_relaxed);
	if (renamed)
		*renamed = true;
	fd = open(sb_priv->sb_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	ret = fsync(fd) == 0 ? 0 : -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;

out_file:
	if (close(fd) < 0 && !ret)
		ret = -errno;
out_unlink:
	unlink(tmp_path);
	return ret;
}

static int posix_inode_sync_checked(struct inode *inode, bool *renamed)
{
	bool meta_renamed = false, layout_renamed = false;
	int ret;

	if (renamed)
		*renamed = false;
	if (!inode || !inode->i_sb || !S_ISREG(inode->i_mode))
		return -EOPNOTSUPP;
	ret = posix_inode_meta_sync(inode, &meta_renamed);
	if (!ret)
		ret = posix_layout_sync_checked(inode, &layout_renamed);
	if (renamed)
		*renamed = meta_renamed || layout_renamed;
	return ret;
}

static void posix_inode_sync(struct inode *inode)
{
	struct posix_sb_private *sb_priv = inode->i_sb->sb_storage_private;
	char path[PATH_MAX], tmp_path[PATH_MAX];
	int fd;
	int ret = posix_inode_meta_sync(inode, NULL);

	if (ret)
		LOG("inode metadata sync failed: %s", strerror(-ret));
	if (!sb_priv)
		return;

	if (S_ISLNK(inode->i_mode) && inode->i_symlink) {
		snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".lnk",
			 sb_priv->sb_dir, inode->i_ino);
		snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%lu", path,
			 (unsigned long)pthread_self());
		fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			size_t len = strlen(inode->i_symlink);
			if (write(fd, inode->i_symlink, len) == (ssize_t)len) {
				if (reffs_fdatasync(fd) < 0) {
					int err = errno;
					LOG("fdatasync %s failed: %s", tmp_path,
					    strerror(err));
					close(fd);
					unlink(tmp_path);
				} else {
					close(fd);
					if (rename(tmp_path, path) < 0) {
						LOG("rename %s to %s failed: %s",
						    tmp_path, path,
						    strerror(errno));
						unlink(tmp_path);
					}
				}
			} else {
				LOG("Failed to write symlink target to %s",
				    tmp_path);
				close(fd);
				unlink(tmp_path);
			}
		}
	}

	ret = posix_layout_sync_checked(inode, NULL);
	if (ret)
		LOG("layout sync failed: %s", strerror(-ret));
}

static void posix_dir_sync(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct posix_sb_private *sb_priv = sb->sb_storage_private;
	if (!sb_priv || !inode->i_dirent)
		return;

	trace_fs_inode(inode, __func__, __LINE__);
	struct reffs_dirent *self = inode->i_dirent;

	char path[PATH_MAX];
	char tmp_path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".dir", sb_priv->sb_dir,
		 inode->i_ino);
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

	int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0) {
		LOG("Failed to open directory file %s: %s", tmp_path,
		    strerror(errno));
		return;
	}

	struct reffs_disk_header hdr = {
		.rdh_magic = REFFS_DISK_MAGIC_DIR,
		.rdh_version = REFFS_DISK_VERSION_1,
	};
	if (write(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
		LOG("write dir header failed");
		close(fd);
		unlink(tmp_path);
		return;
	}

	if (write(fd, &self->rd_cookie_next, sizeof(self->rd_cookie_next)) !=
	    sizeof(self->rd_cookie_next)) {
		LOG("write cookie_next failed");
		close(fd);
		unlink(tmp_path);
		return;
	}

	/*
	 * Snapshot children under rcu_read_lock without doing any I/O.
	 * Blocking inside rcu_read_lock (e.g. write()) is a RCU violation.
	 * Take a dirent_get ref on each child so they remain valid after the
	 * read-side critical section ends.
	 */
#define POSIX_DIR_SNAPSHOT_MAX 4096
	struct reffs_dirent *snap[POSIX_DIR_SNAPSHOT_MAX];
	int snap_n = 0;

	bool snap_truncated = false;
	rcu_read_lock();
	struct reffs_dirent *rd;
	cds_list_for_each_entry_rcu(rd, &inode->i_dirent->rd_children,
				    rd_siblings) {
		if (snap_n >= POSIX_DIR_SNAPSHOT_MAX) {
			snap_truncated = true;
			break;
		}
		struct reffs_dirent *held = dirent_get(rd);
		if (held)
			snap[snap_n++] = held;
	}
	rcu_read_unlock();
	/* LOG after the read-side critical section: fprintf can block. */
	if (snap_truncated)
		LOG("posix_dir_sync: ino %" PRIu64 " has >%d children, "
		    "truncating .dir snapshot",
		    inode->i_ino, POSIX_DIR_SNAPSHOT_MAX);

	/* Write outside the RCU read-side critical section. */
	bool ok = true;
	for (int i = 0; i < snap_n && ok; i++) {
		uint64_t cookie = snap[i]->rd_cookie;
		/*
		 * Use rd_ino (authoritative) rather than rd_inode->i_ino
		 * so we can write even if rd_inode was evicted.
		 */
		uint64_t ino = snap[i]->rd_ino;
		uint16_t name_len = strlen(snap[i]->rd_name);

		ok = write(fd, &cookie, sizeof(cookie)) == sizeof(cookie) &&
		     write(fd, &ino, sizeof(ino)) == sizeof(ino) &&
		     write(fd, &name_len, sizeof(name_len)) ==
			     sizeof(name_len) &&
		     write(fd, snap[i]->rd_name, name_len) == (ssize_t)name_len;
	}
	for (int i = 0; i < snap_n; i++)
		dirent_put(snap[i]);

	if (!ok) {
		LOG("posix_dir_sync: write failed for ino %" PRIu64
		    ", leaving existing .dir intact",
		    inode->i_ino);
		close(fd);
		unlink(tmp_path);
		return;
	}

	if (reffs_fdatasync(fd) < 0) {
		int err = errno;
		LOG("posix_dir_sync: fdatasync %s failed: %s", tmp_path,
		    strerror(err));
		close(fd);
		unlink(tmp_path);
		return;
	}
	close(fd);
	if (rename(tmp_path, path) < 0) {
		int err = errno;
		LOG("rename %s to %s failed: %s", tmp_path, path,
		    strerror(err));
		unlink(tmp_path);
	}
}

/*
 * inode_load_from_disk -- previously posix_inode_alloc.
 *
 * Called by the storage backend's inode_alloc hook after the inode has
 * already been inserted into sb_inodes by inode_alloc().  Its job is to
 * populate the inode fields from the on-disk .meta file.
 *
 * If no .meta file exists this is a brand-new inode; return 0 and let the
 * caller set fields (mode, nlink, etc.) as needed.
 */
static int inode_load_from_disk(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct posix_sb_private *sb_priv = sb->sb_storage_private;

	if (!sb_priv)
		return -EINVAL;

	trace_fs_inode(inode, __func__, __LINE__);

	struct inode_disk id;
	struct reffs_disk_header hdr;
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".meta", sb_priv->sb_dir,
		 inode->i_ino);

	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		if (errno == ENOENT)
			return 0; /* New inode, nothing to load */
		return -errno;
	}

	if (read(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
		close(fd);
		return -EIO;
	}

	if (hdr.rdh_magic != REFFS_DISK_MAGIC_META) {
		LOG("Invalid magic 0x%x for %s", hdr.rdh_magic, path);
		close(fd);
		return -EINVAL;
	}

	if (hdr.rdh_version != REFFS_DISK_VERSION_1) {
		LOG("Unsupported meta version %u for %s", hdr.rdh_version,
		    path);
		close(fd);
		return -EOPNOTSUPP;
	}
	/* V1 has one fixed inode_disk record.  Do not let a newer envelope
	 * masquerade as V1 by appending fields behind that record. */
	struct stat st;
	if (fstat(fd, &st) < 0) {
		int ret = -errno;
		close(fd);
		return ret;
	}
	if (st.st_size < (off_t)(sizeof(hdr) + sizeof(id))) {
		close(fd);
		return -EIO;
	}
	if (st.st_size != (off_t)(sizeof(hdr) + sizeof(id))) {
		close(fd);
		return -EINVAL;
	}

	if (read(fd, &id, sizeof(id)) != sizeof(id)) {
		close(fd);
		return -EIO;
	}
	close(fd);

	inode->i_uid = id.id_uid;
	inode->i_gid = id.id_gid;
	inode->i_nlink = id.id_nlink;
	inode->i_mode = id.id_mode;
	inode->i_size = id.id_size;
	inode->i_atime = id.id_atime;
	inode->i_ctime = id.id_ctime;
	inode->i_mtime = id.id_mtime;
	inode->i_btime = id.id_btime;
	atomic_store_explicit(&inode->i_changeid, id.id_changeid,
			      memory_order_relaxed);
	inode->i_attr_flags = id.id_attr_flags;
	inode->i_parent_ino = id.id_parent_ino;
	inode->i_dev_major = id.id_dev_major;
	inode->i_dev_minor = id.id_dev_minor;
	inode->i_sec_label_lfs = id.id_sec_label_lfs;
	inode->i_sec_label_pi = id.id_sec_label_pi;
	inode->i_sec_label_len = id.id_sec_label_len;
	if (id.id_sec_label_len > 0 &&
	    id.id_sec_label_len <= REFFS_SEC_LABEL_MAX)
		memcpy(inode->i_sec_label, id.id_sec_label,
		       id.id_sec_label_len);

	if (inode->i_ino >= sb->sb_next_ino)
		sb->sb_next_ino = inode->i_ino + 1;

	/* Re-open the data file if it exists. */
	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".dat", sb_priv->sb_dir,
		 inode->i_ino);
	if (!inode->i_db && access(path, F_OK) == 0) {
		inode->i_db = data_block_alloc(inode, NULL, 0, 0);
		if (inode->i_db) {
			size_t db_size = inode->i_db->db_size;
			atomic_fetch_add_explicit(&sb->sb_bytes_used, db_size,
						  memory_order_relaxed);

			inode->i_used = db_size / sb->sb_block_size +
					(db_size % sb->sb_block_size ? 1 : 0);
		}
	}

	/*
	 * MDS inodes with pNFS layouts have i_size set (from
	 * LAYOUTCOMMIT) but no local .dat file -- data lives on the DS.
	 * Compute i_used from i_size so GETATTR returns correct
	 * space_used and the client sees correct st_blocks.
	 */
	if (!inode->i_db && inode->i_size > 0) {
		inode->i_used = inode->i_size / sb->sb_block_size +
				(inode->i_size % sb->sb_block_size ? 1 : 0);
		atomic_fetch_add_explicit(&sb->sb_bytes_used,
					  (size_t)inode->i_size,
					  memory_order_relaxed);
	}

	/* Re-load symlink target if it exists. */
	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".lnk", sb_priv->sb_dir,
		 inode->i_ino);
	if (!inode->i_symlink && access(path, F_OK) == 0) {
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			struct stat st;
			if (fstat(fd, &st) == 0) {
				inode->i_symlink = malloc(st.st_size + 1);
				if (inode->i_symlink) {
					if (read(fd, inode->i_symlink,
						 st.st_size) ==
					    (ssize_t)st.st_size) {
						inode->i_symlink[st.st_size] =
							'\0';
					} else {
						free(inode->i_symlink);
						inode->i_symlink = NULL;
					}
				}
			}
			close(fd);
		}
	}

	/* Re-load layout segments if they exist (MDS mode). */
	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".layouts",
		 sb_priv->sb_dir, inode->i_ino);
	if (!inode->i_layout_segments) {
		fd = open(path, O_RDONLY);
		if (fd < 0) {
			if (errno != ENOENT)
				return -errno;
		} else {
			struct reffs_disk_header hdr;
			uint32_t count;
			bool ok = true;
			int layout_error = -EINVAL;
			struct stat st;

			if (fstat(fd, &st) < 0) {
				layout_error = -errno;
				ok = false;
			}
			if (ok &&
			    (st.st_size < (off_t)(sizeof(hdr) + sizeof(count) +
						  sizeof(uint64_t)) ||
			     !S_ISREG(st.st_mode)))
				ok = false;

			ok = ok && read(fd, &hdr, sizeof(hdr)) == sizeof(hdr);
			ok = ok && hdr.rdh_magic == REFFS_DISK_MAGIC_LAY;
			if (ok && hdr.rdh_version != REFFS_DISK_VERSION_1 &&
			    hdr.rdh_version != REFFS_DISK_VERSION_2) {
				layout_error = -EOPNOTSUPP;
				ok = false;
			}
			ok = ok &&
			     read(fd, &count, sizeof(count)) == sizeof(count);
			uint64_t gen_disk = 0;
			ok = ok && read(fd, &gen_disk, sizeof(gen_disk)) ==
					   sizeof(gen_disk);
			if (ok && hdr.rdh_version == REFFS_DISK_VERSION_2 &&
			    count == 0)
				ok = false;
			/* Every segment needs at least its fixed-size header. */
			if (ok &&
			    count > (uint64_t)(st.st_size - sizeof(hdr) -
					       sizeof(count) -
					       sizeof(gen_disk)) /
					    (sizeof(struct layout_segment_disk) +
					     (hdr.rdh_version ==
							      REFFS_DISK_VERSION_2 ?
						      LAYOUT_SEG_V2_TAG_SIZE :
						      0)))
				ok = false;

			if (ok && count > 0) {
				struct layout_segments *lss =
					layout_segments_alloc();
				if (!lss) {
					layout_error = -ENOMEM;
					ok = false;
				} else {
					for (uint32_t s = 0; ok && s < count;
					     s++) {
						struct layout_segment_disk lsd;
						uint32_t encoding_type =
							LAYOUT_ENCODING_UNKNOWN;

						ok = read(fd, &lsd,
							  sizeof(lsd)) ==
						     sizeof(lsd);
						if (!ok)
							break;
						if (hdr.rdh_version ==
						    REFFS_DISK_VERSION_2) {
							ok = read(fd,
								  &encoding_type,
								  LAYOUT_SEG_V2_TAG_SIZE) ==
							     LAYOUT_SEG_V2_TAG_SIZE;
							if (!ok)
								break;
						}
						if (lsd.ls_nfiles >
						    LAYOUT_SEG_MAX_FILES) {
							ok = false;
							break;
						}

						struct layout_data_file *files =
							calloc(lsd.ls_nfiles,
							       sizeof(*files));
						if (!files) {
							layout_error = -ENOMEM;
							ok = false;
							break;
						}

						for (uint32_t f = 0;
						     ok && f < lsd.ls_nfiles;
						     f++) {
							struct layout_data_file_disk
								ldfd;
							ok = read(fd, &ldfd,
								  sizeof(ldfd)) ==
							     sizeof(ldfd);
							if (!ok)
								break;
							if (ldfd.ldf_fh_len >
							    LAYOUT_SEG_MAX_FH) {
								ok = false;
								break;
							}
							files[f].ldf_dstore_id =
								ldfd.ldf_dstore_id;
							files[f].ldf_fh_len =
								ldfd.ldf_fh_len;
							memcpy(files[f].ldf_fh,
							       ldfd.ldf_fh,
							       ldfd.ldf_fh_len);
							files[f].ldf_size =
								ldfd.ldf_size;
							files[f].ldf_atime =
								ldfd.ldf_atime;
							files[f].ldf_mtime =
								ldfd.ldf_mtime;
							files[f].ldf_ctime =
								ldfd.ldf_ctime;
							files[f].ldf_uid =
								ldfd.ldf_uid;
							files[f].ldf_gid =
								ldfd.ldf_gid;
							files[f].ldf_mode =
								ldfd.ldf_mode;
							files[f].ldf_flags =
								ldfd.ldf_flags;
						}

						if (ok) {
							/*
							 * Map a zero
							 * ls_checksum_algorithm
							 * on load to CRC32 --
							 * see layout_segment.h
							 * for the rationale.
							 */
							uint32_t alg =
								lsd.ls_checksum_algorithm;

							if (alg ==
							    LAYOUT_CHECKSUM_ALG_NONE)
								alg = LAYOUT_CHECKSUM_ALG_CRC32;
							struct layout_segment seg = {
								.ls_offset =
									lsd.ls_offset,
								.ls_length =
									lsd.ls_length,
								.ls_stripe_unit =
									lsd.ls_stripe_unit,
								.ls_k = lsd.ls_k,
								.ls_m = lsd.ls_m,
								.ls_nfiles =
									lsd.ls_nfiles,
								.ls_layout_type =
									lsd.ls_layout_type,
								.ls_checksum_algorithm =
									alg,
								.ls_encoding_type =
									encoding_type,
								.ls_files =
									files,
							};

							if (hdr.rdh_version ==
								    REFFS_DISK_VERSION_2 &&
							    !layout_segment_encoding_valid(
								    &seg)) {
								free(files);
								ok = false;
							} else if (layout_segments_add(
									   lss,
									   &seg) !=
								   0) {
								free(files);
								layout_error =
									-ENOMEM;
								ok = false;
							}
						} else {
							free(files);
						}
					}

					if (ok && lseek(fd, 0, SEEK_CUR) !=
							  st.st_size)
						ok = false;
					if (ok) {
						/*
						 * Reconstruction used
						 * layout_segments_add which
						 * bumps lss_gen; overwrite
						 * with the persisted value
						 * so the gen surfaces
						 * unchanged across a
						 * sync/load round-trip.
						 */
						atomic_store_explicit(
							&lss->lss_gen, gen_disk,
							memory_order_relaxed);
						atomic_store_explicit(
							&lss->lss_disk_version,
							hdr.rdh_version,
							memory_order_relaxed);
						inode->i_layout_segments = lss;
					} else {
						layout_segments_free(lss);
					}
				}
			} else if (ok && lseek(fd, 0, SEEK_CUR) != st.st_size) {
				ok = false;
			}
			close(fd);
			if (!ok) {
				LOG("Cannot recover layout %s: %d", path,
				    layout_error);
				return layout_error;
			}
		}
	}

	trace_fs_inode(inode, __func__, __LINE__);

	return 0;
}

/* ------------------------------------------------------------------ */
/* Directory scan helpers                                               */
/* ------------------------------------------------------------------ */

/*
 * posix_dir_open -- open and validate a .dir file for dir_ino.
 * On success *fd_out is a readable fd positioned just after the header
 * and cookie_next field.  Caller must close(*fd_out).
 * Returns 0, ENOENT (file missing), or another errno.
 */
static int posix_dir_open(struct super_block *sb, uint64_t dir_ino, int *fd_out)
{
	struct posix_sb_private *sb_priv = sb->sb_storage_private;
	if (!sb_priv)
		return -EINVAL;

	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".dir", sb_priv->sb_dir,
		 dir_ino);

	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -errno; /* ENOENT if evicted before first dir_sync */

	struct reffs_disk_header hdr;
	if (read(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
		close(fd);
		return -EIO;
	}
	if (hdr.rdh_magic != REFFS_DISK_MAGIC_DIR) {
		LOG("Bad magic 0x%x in %s", hdr.rdh_magic, path);
		close(fd);
		return -EINVAL;
	}
	if (hdr.rdh_version != REFFS_DISK_VERSION_1) {
		LOG("Unsupported dir version %u in %s", hdr.rdh_version, path);
		close(fd);
		return -EOPNOTSUPP;
	}

	/* Skip cookie_next */
	uint64_t cookie_next;
	if (read(fd, &cookie_next, sizeof(cookie_next)) !=
	    sizeof(cookie_next)) {
		close(fd);
		return -EIO;
	}

	*fd_out = fd;
	return 0;
}

/*
 * posix_dir_find_entry_by_ino -- scan dir_ino's .dir file for child_ino.
 *
 * Wire format per entry: uint64_t cookie, uint64_t ino,
 *                        uint16_t name_len, char name[name_len]
 */
static int posix_dir_find_entry_by_ino(struct super_block *sb, uint64_t dir_ino,
				       uint64_t child_ino, char *name_out,
				       size_t name_max, uint64_t *cookie_out)
{
	int fd;
	int err = posix_dir_open(sb, dir_ino, &fd);
	if (err)
		return err;

	err = -ENOENT;
	for (;;) {
		uint64_t cookie, ino;
		uint16_t name_len;

		if (read(fd, &cookie, sizeof(cookie)) != sizeof(cookie))
			break; /* EOF or error */
		if (read(fd, &ino, sizeof(ino)) != sizeof(ino))
			break;
		if (read(fd, &name_len, sizeof(name_len)) != sizeof(name_len))
			break;

		if (name_len > REFFS_MAX_NAME) {
			LOG("corrupt name_len %u in dir ino %" PRIu64, name_len,
			    dir_ino);
			err = -EIO;
			break;
		}

		char name_buf[REFFS_MAX_NAME + 1];
		if (read(fd, name_buf, name_len) != name_len)
			break;
		name_buf[name_len] = '\0';

		if (ino == child_ino) {
			size_t copy = name_len < name_max - 1 ? name_len :
								name_max - 1;
			memcpy(name_out, name_buf, copy);
			name_out[copy] = '\0';
			*cookie_out = cookie;
			err = 0;
			break;
		}
	}

	close(fd);
	return err;
}

/*
 * posix_dir_find_entry_by_name -- scan dir_ino's .dir file for 'name'.
 */
static int posix_dir_find_entry_by_name(struct super_block *sb,
					uint64_t dir_ino, const char *name,
					uint64_t *child_ino_out,
					uint64_t *cookie_out)
{
	int fd;
	int err = posix_dir_open(sb, dir_ino, &fd);
	if (err)
		return err;

	size_t target_len = strlen(name);
	err = -ENOENT;

	for (;;) {
		uint64_t cookie, ino;
		uint16_t name_len;

		if (read(fd, &cookie, sizeof(cookie)) != sizeof(cookie))
			break;
		if (read(fd, &ino, sizeof(ino)) != sizeof(ino))
			break;
		if (read(fd, &name_len, sizeof(name_len)) != sizeof(name_len))
			break;

		if (name_len > REFFS_MAX_NAME) {
			LOG("corrupt name_len %u in dir ino %" PRIu64, name_len,
			    dir_ino);
			err = -EIO;
			break;
		}

		char name_buf[REFFS_MAX_NAME + 1];
		if (read(fd, name_buf, name_len) != name_len)
			break;
		name_buf[name_len] = '\0';

		if (name_len == target_len &&
		    memcmp(name_buf, name, target_len) == 0) {
			*child_ino_out = ino;
			*cookie_out = cookie;
			err = 0;
			break;
		}
	}

	close(fd);
	return err;
}

/*
 * posix_inode_free -- md-side cleanup only.
 *
 * Unlinks metadata files (.meta, .dir, .lnk, .layouts).  The .dat file
 * is handled by the data backend's inode_cleanup function, wired in
 * by the composer.
 */
static void posix_inode_free(struct inode *inode)
{
	struct super_block *sb = inode->i_sb;
	struct posix_sb_private *sb_priv = sb->sb_storage_private;
	if (!sb_priv)
		return;

	trace_fs_inode(inode, __func__, __LINE__);

	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".meta", sb_priv->sb_dir,
		 inode->i_ino);
	unlink(path);

	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".dir", sb_priv->sb_dir,
		 inode->i_ino);
	unlink(path);

	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".lnk", sb_priv->sb_dir,
		 inode->i_ino);
	unlink(path);

	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".layouts",
		 sb_priv->sb_dir, inode->i_ino);
	unlink(path);
}

/* ------------------------------------------------------------------ */
/* Recovery                                                            */
/* ------------------------------------------------------------------ */

static int posix_recover_directory_recursive(struct reffs_dirent *parent)
{
	struct inode *inode = parent->rd_inode;
	struct super_block *sb = inode->i_sb;
	struct posix_sb_private *sb_priv = sb->sb_storage_private;
	if (!sb_priv)
		return -EINVAL;

	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/ino_%" PRIu64 ".dir", sb_priv->sb_dir,
		 inode->i_ino);

	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return errno == ENOENT ? 0 : -errno;
	int ret = 0;

	struct reffs_disk_header hdr;
	if (read(fd, &hdr, sizeof(hdr)) != sizeof(hdr)) {
		ret = -EIO;
		goto out;
	}

	if (hdr.rdh_magic != REFFS_DISK_MAGIC_DIR) {
		LOG("Invalid directory magic 0x%x for %s", hdr.rdh_magic, path);
		ret = -EINVAL;
		goto out;
	}

	if (hdr.rdh_version != REFFS_DISK_VERSION_1) {
		LOG("Unsupported directory version %u for %s", hdr.rdh_version,
		    path);
		ret = -EOPNOTSUPP;
		goto out;
	}

	uint64_t cookie_next;
	if (read(fd, &cookie_next, sizeof(cookie_next)) !=
	    sizeof(cookie_next)) {
		ret = -EIO;
		goto out;
	}
	parent->rd_cookie_next = cookie_next;

	uint64_t cookie;
	uint64_t ino;
	uint16_t name_len;
	char name[256];

	ssize_t nread;
	while ((nread = read(fd, &cookie, sizeof(cookie))) != 0) {
		if (nread != sizeof(cookie) ||
		    read(fd, &ino, sizeof(ino)) != sizeof(ino)) {
			ret = -EIO;
			break;
		}
		if (read(fd, &name_len, sizeof(name_len)) != sizeof(name_len)) {
			ret = -EIO;
			break;
		}
		if (name_len >= sizeof(name)) {
			ret = -EINVAL;
			break; /* corrupt entry */
		}
		if (read(fd, name, name_len) != (ssize_t)name_len) {
			ret = -EIO;
			break;
		}
		name[name_len] = '\0';

		/* ino=0 is never valid (root is ino=1).  Skip entries
		 * that were corrupted when a directory sync ran after
		 * a recovery that failed to set rd_ino. */
		if (ino == 0) {
			TRACE("skipping corrupt dir entry '%s' ino=0 in %s",
			      name, path);
			continue;
		}

		struct reffs_dirent *rd = dirent_alloc(
			parent, name, reffs_life_action_load, false);
		if (rd) {
			rd->rd_cookie = cookie;
			/* Set rd_ino from the on-disk value before attaching
			 * the inode so that posix_dir_sync writes the correct
			 * ino back to disk; without this, the next dir sync
			 * would persist ino=0 for all recovered entries. */
			rd->rd_ino = ino;
			struct inode *recovered = inode_alloc(sb, ino);
			if (recovered) {
				dirent_attach_inode(rd, recovered);
				if (S_ISDIR(recovered->i_mode))
					ret = posix_recover_directory_recursive(
						rd);
				inode_active_put(recovered);
			} else {
				ret = -EIO;
			}
			dirent_put(rd);
		} else {
			ret = -ENOMEM;
		}
		if (ret)
			break;
	}
out:
	close(fd);
	return ret;
}

static int posix_recover(struct super_block *sb)
{
	struct posix_sb_private *sb_priv = sb->sb_storage_private;
	if (!sb_priv || !sb->sb_backend_path)
		return -EINVAL;

	/* Scan directory for all .meta files to find max inode number */
	DIR *dir = opendir(sb_priv->sb_dir);
	if (dir) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL) {
			uint64_t ino;
			if (sscanf(de->d_name, "ino_%" SCNu64 ".meta", &ino) ==
			    1) {
				if (ino >= sb->sb_next_ino)
					sb->sb_next_ino = ino + 1;
			} else if (strstr(de->d_name, ".tmp")) {
				char tmp_path[PATH_MAX];
				snprintf(tmp_path, sizeof(tmp_path), "%s/%s",
					 sb_priv->sb_dir, de->d_name);
				TRACE("Deleting stray tmp file %s", tmp_path);
				unlink(tmp_path);
			}
		}
		closedir(dir);
	} else {
		return -errno;
	}

	/* Load root inode fields from disk */
	struct inode *root_inode = sb->sb_dirent->rd_inode;
	if (sb->sb_ops->inode_alloc) {
		int ret = sb->sb_ops->inode_alloc(root_inode);
		if (ret)
			return ret;
	}

	/* Walk directory tree recursively */
	return posix_recover_directory_recursive(sb->sb_dirent);
}

/*
 * posix_storage_ops -- md template for POSIX metadata backend.
 *
 * Data function pointers (db_*) are intentionally NULL here.
 * They are populated by reffs_backend_compose() from the data
 * backend template.
 */
const struct reffs_storage_ops posix_storage_ops = {
	.type = REFFS_STORAGE_POSIX,
	.name = "posix",
	.sb_alloc = posix_sb_alloc,
	.sb_free = posix_sb_free,
	.inode_alloc = inode_load_from_disk,
	.inode_free = posix_inode_free,
	.inode_sync = posix_inode_sync,
	.inode_sync_checked = posix_inode_sync_checked,
	.dir_sync = posix_dir_sync,
	.dir_find_entry_by_ino = posix_dir_find_entry_by_ino,
	.dir_find_entry_by_name = posix_dir_find_entry_by_name,
	.recover = posix_recover,
};
