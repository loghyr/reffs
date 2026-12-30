/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/random.h>
#include <unistd.h>

#include "reffs/backend.h"
#include "reffs/inode.h"
#include "reffs/root_identity.h"
#include "reffs/v4_inode_io.h"
#include "reffs/v4_inode_legacy.h"

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool same_file(const struct stat *before, const struct stat *after)
{
	return before->st_dev == after->st_dev &&
	       before->st_ino == after->st_ino &&
	       before->st_size == after->st_size &&
	       before->st_mtim.tv_sec == after->st_mtim.tv_sec &&
	       before->st_mtim.tv_nsec == after->st_mtim.tv_nsec &&
	       before->st_ctim.tv_sec == after->st_ctim.tv_sec &&
	       before->st_ctim.tv_nsec == after->st_ctim.tv_nsec;
}

int reffs_v4_inode_legacy_preview_at(int sb_dirfd, uint64_t inode_no,
				     const uint8_t store_id[16],
				     const uint8_t super_id[16],
				     const uint8_t file_id[16],
				     struct reffs_v4_inode_record *result)
{
	struct {
		struct reffs_disk_header header;
		struct inode_disk inode;
	} legacy;
	struct reffs_v4_inode_record candidate = { 0 };
	struct stat before, after;
	char name[64];
	uint8_t encoded[REFFS_V4_INODE_MAX_LEN];
	size_t done = 0, written = 0;
	int fd, n, ret = 0;

	if (sb_dirfd < 0 || !inode_no || !store_id || !super_id || !file_id ||
	    !result || !nonzero_id(store_id) || !nonzero_id(super_id) ||
	    !nonzero_id(file_id))
		return -EINVAL;
	n = snprintf(name, sizeof(name), "ino_%" PRIu64 ".meta", inode_no);
	if (n < 0 || (size_t)n >= sizeof(name))
		return -EINVAL;
	fd = openat(sb_dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size != (off_t)sizeof(legacy)) {
		ret = -EBADMSG;
		goto out;
	}
	while (done < sizeof(legacy)) {
		ssize_t got = read(fd, (uint8_t *)&legacy + done,
				   sizeof(legacy) - done);

		if (got > 0) {
			done += (size_t)got;
			continue;
		}
		if (got < 0 && errno == EINTR)
			continue;
		ret = got < 0 ? -errno : -EBADMSG;
		goto out;
	}
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (!same_file(&before, &after) ||
	    legacy.header.rdh_magic != REFFS_DISK_MAGIC_META ||
	    legacy.header.rdh_version != REFFS_DISK_VERSION_1) {
		ret = -EBADMSG;
		goto out;
	}
	if (legacy.inode.id_dacl_count || legacy.inode.id_sacl_count ||
	    legacy.inode.id_xattr_count) {
		ret = -EOPNOTSUPP;
		goto out;
	}
	memcpy(candidate.store_id, store_id, 16);
	memcpy(candidate.super_id, super_id, 16);
	memcpy(candidate.file_id, file_id, 16);
	candidate.inode_no = inode_no;
	candidate.revision = 1;
	candidate.phase = REFFS_V4_INODE_PREPARING;
	candidate.metadata.uid = legacy.inode.id_uid;
	candidate.metadata.gid = legacy.inode.id_gid;
	candidate.metadata.nlink = legacy.inode.id_nlink;
	candidate.metadata.mode = legacy.inode.id_mode;
	candidate.metadata.size = legacy.inode.id_size;
	candidate.metadata.times[0].seconds = legacy.inode.id_atime.tv_sec;
	candidate.metadata.times[0].nanoseconds = legacy.inode.id_atime.tv_nsec;
	candidate.metadata.times[1].seconds = legacy.inode.id_btime.tv_sec;
	candidate.metadata.times[1].nanoseconds = legacy.inode.id_btime.tv_nsec;
	candidate.metadata.times[2].seconds = legacy.inode.id_ctime.tv_sec;
	candidate.metadata.times[2].nanoseconds = legacy.inode.id_ctime.tv_nsec;
	candidate.metadata.times[3].seconds = legacy.inode.id_mtime.tv_sec;
	candidate.metadata.times[3].nanoseconds = legacy.inode.id_mtime.tv_nsec;
	candidate.metadata.changeid = legacy.inode.id_changeid;
	candidate.metadata.attr_flags = legacy.inode.id_attr_flags;
	candidate.metadata.parent_ino = legacy.inode.id_parent_ino;
	candidate.metadata.dev_major = legacy.inode.id_dev_major;
	candidate.metadata.dev_minor = legacy.inode.id_dev_minor;
	candidate.metadata.sec_label_lfs = legacy.inode.id_sec_label_lfs;
	candidate.metadata.sec_label_pi = legacy.inode.id_sec_label_pi;
	candidate.metadata.sec_label_len = legacy.inode.id_sec_label_len;
	if (candidate.metadata.sec_label_len > REFFS_V4_INODE_MAX_LABEL) {
		ret = -EBADMSG;
		goto out;
	}
	memcpy(candidate.metadata.sec_label, legacy.inode.id_sec_label,
	       candidate.metadata.sec_label_len);
	ret = reffs_v4_inode_encode(&candidate, encoded, sizeof(encoded),
				    &written);
	if (ret) {
		if (ret == -EINVAL)
			ret = -EBADMSG;
		goto out;
	}
	if (close(fd) < 0)
		return -errno;
	*result = candidate;
	return 0;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret;
}

int reffs_v4_inode_legacy_preview_bound_at(const char *backend_path,
					   int sb_dirfd, uint64_t inode_no,
					   const uint8_t file_id[16],
					   struct reffs_v4_inode_record *result)
{
	struct stat supplied, expected;
	uuid_t store_id, super_id;
	uint32_t version;
	int backend_fd, expected_fd, ret;

	if (!backend_path || sb_dirfd < 0 || !inode_no || !file_id || !result ||
	    !nonzero_id(file_id))
		return -EINVAL;
	ret = reffs_root_identity_probe_version(backend_path, store_id,
						super_id, &version);
	if (ret)
		return ret;
	if (version != REFFS_DISK_VERSION_2)
		return -EAGAIN;
	backend_fd = open(backend_path,
			  O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (backend_fd < 0)
		return -errno;
	expected_fd = openat(backend_fd, "sb_1",
			     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (expected_fd < 0) {
		ret = -errno;
		goto close_backend;
	}
	if (fstat(sb_dirfd, &supplied) < 0 ||
	    fstat(expected_fd, &expected) < 0) {
		ret = -errno;
		goto close_expected;
	}
	if (supplied.st_dev != expected.st_dev ||
	    supplied.st_ino != expected.st_ino) {
		ret = -EXDEV;
		goto close_expected;
	}
	ret = 0;
close_expected:
	if (close(expected_fd) < 0 && !ret)
		ret = -errno;
close_backend:
	if (close(backend_fd) < 0 && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_inode_legacy_preview_at(sb_dirfd, inode_no, store_id,
						super_id, file_id, result);
}

int reffs_v4_inode_legacy_match_preparing_at(
	const char *backend_path, int sb_dirfd, int staged_dirfd,
	const char *staged_name, uint64_t inode_no,
	struct reffs_v4_inode_record *result)
{
	struct reffs_v4_inode_record staged, preview;
	uint8_t staged_bytes[REFFS_V4_INODE_MAX_LEN];
	uint8_t preview_bytes[REFFS_V4_INODE_MAX_LEN];
	uuid_t store_id, super_id;
	size_t staged_len = 0, preview_len = 0;
	uint32_t version;
	int ret;

	if (!backend_path || sb_dirfd < 0 || staged_dirfd < 0 || !staged_name ||
	    !inode_no || !result)
		return -EINVAL;
	ret = reffs_root_identity_probe_version(backend_path, store_id,
						super_id, &version);
	if (ret)
		return ret;
	if (version != REFFS_DISK_VERSION_2)
		return -EAGAIN;
	ret = reffs_v4_inode_read_at(staged_dirfd, staged_name, store_id,
				     super_id, inode_no, &staged);
	if (ret)
		return ret;
	if (staged.phase != REFFS_V4_INODE_PREPARING)
		return -ESTALE;
	ret = reffs_v4_inode_legacy_preview_bound_at(
		backend_path, sb_dirfd, inode_no, staged.file_id, &preview);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(&staged, staged_bytes, sizeof(staged_bytes),
				    &staged_len);
	if (ret)
		return ret;
	ret = reffs_v4_inode_encode(&preview, preview_bytes,
				    sizeof(preview_bytes), &preview_len);
	if (ret)
		return ret;
	if (staged_len != preview_len ||
	    memcmp(staged_bytes, preview_bytes, staged_len))
		return -ESTALE;
	*result = staged;
	return 0;
}

static int new_birth_id(uint8_t id[16])
{
	size_t done = 0;

	while (done < 16) {
		ssize_t n = getrandom(id + done, 16 - done, 0);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? -errno : -EIO;
	}
	id[6] = (id[6] & 0x0f) | 0x40;
	id[8] = (id[8] & 0x3f) | 0x80;
	return 0;
}

int reffs_v4_inode_legacy_stage_at(const char *backend_path, int sb_dirfd,
				   int staged_dirfd, uint64_t inode_no,
				   struct reffs_v4_inode_record *result,
				   bool *linked)
{
	struct reffs_v4_inode_record candidate, cold;
	struct stat source_dir, staged_dir, existing;
	char final_name[64], temp_name[64];
	uint8_t file_id[16];
	bool published = false, has_temp, has_final;
	int n, ret;

	if (!backend_path || sb_dirfd < 0 || staged_dirfd < 0 || !inode_no ||
	    !result || !linked)
		return -EINVAL;
	*linked = false;
	if (fstat(sb_dirfd, &source_dir) < 0 ||
	    fstat(staged_dirfd, &staged_dir) < 0)
		return -errno;
	if (!S_ISDIR(source_dir.st_mode) || !S_ISDIR(staged_dir.st_mode) ||
	    (source_dir.st_dev == staged_dir.st_dev &&
	     source_dir.st_ino == staged_dir.st_ino))
		return -EXDEV;
	n = snprintf(final_name, sizeof(final_name), "ino_%" PRIu64 ".meta",
		     inode_no);
	if (n < 0 || (size_t)n >= sizeof(final_name))
		return -EINVAL;
	n = snprintf(temp_name, sizeof(temp_name), ".ino_%" PRIu64 ".tmp",
		     inode_no);
	if (n < 0 || (size_t)n >= sizeof(temp_name))
		return -EINVAL;
	has_temp = fstatat(staged_dirfd, temp_name, &existing,
			   AT_SYMLINK_NOFOLLOW) == 0;
	if (!has_temp && errno != ENOENT)
		return -errno;
	has_final = fstatat(staged_dirfd, final_name, &existing,
			    AT_SYMLINK_NOFOLLOW) == 0;
	if (!has_final && errno != ENOENT)
		return -errno;
	if (has_temp && has_final)
		return -EEXIST;
	if (has_final)
		return reffs_v4_inode_legacy_match_preparing_at(
			backend_path, sb_dirfd, staged_dirfd, final_name,
			inode_no, result);
	if (has_temp) {
		ret = reffs_v4_inode_legacy_match_preparing_at(
			backend_path, sb_dirfd, staged_dirfd, temp_name,
			inode_no, &candidate);
		if (ret)
			return ret;
		ret = reffs_v4_inode_resume_preparing_at(staged_dirfd,
							 temp_name, final_name,
							 &candidate,
							 &published);
		goto after_publish;
	}
	ret = new_birth_id(file_id);
	if (ret)
		return ret;
	ret = reffs_v4_inode_legacy_preview_bound_at(
		backend_path, sb_dirfd, inode_no, file_id, &candidate);
	if (ret)
		return ret;
	ret = reffs_v4_inode_publish_preparing_at(
		staged_dirfd, temp_name, final_name, &candidate, &published);
after_publish:
	*linked = published;
	if (ret)
		return ret;
	ret = reffs_v4_inode_legacy_match_preparing_at(backend_path, sb_dirfd,
						       staged_dirfd, final_name,
						       inode_no, &cold);
	if (ret)
		return ret;
	*result = cold;
	return 0;
}
