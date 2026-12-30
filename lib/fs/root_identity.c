/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/log.h"
#include "reffs/root_identity.h"

#define ROOT_DIR "sb_1"
#define BACKEND_ID "root-backend-id"
#define ROOT_ID "root-identity"
#define BACKEND_MAGIC 0x52424944U /* RBID */
#define ROOT_MAGIC 0x52524944U /* RRID */
#define ID_VERSION 1U
#define ID_CANDIDATE_VERSION 2U
#define ID_LEN 44U

/* Keep the directory sync as one operation so the identity test can fault
 * its publication and restoration paths independently. */
__attribute__((weak)) int reffs_root_identity_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

__attribute__((weak)) int reffs_root_identity_sync_v2_file(int fd)
{
	return fsync(fd);
}

/* The bounded record reader uses this seam for short-read/EINTR fixtures. */
__attribute__((weak)) ssize_t reffs_root_identity_read_record(int fd, void *buf,
						       size_t len)
{
	return read(fd, buf, len);
}

__attribute__((weak)) int reffs_root_identity_replace_v2_record(
	int dirfd, const char *temporary, const char *name)
{
	return renameat(dirfd, temporary, dirfd, name);
}

static uint32_t record_crc(const unsigned char *data, size_t len)
{
	uint32_t crc = ~0U;

	for (size_t i = 0; i < len; i++) {
		crc ^= data[i];
		for (unsigned int bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0xedb88320U & -(crc & 1U));
	}
	return ~crc;
}

static void put_u32(unsigned char *dst, uint32_t value)
{
	value = htonl(value);
	memcpy(dst, &value, sizeof(value));
}

static uint32_t get_u32(const unsigned char *src)
{
	uint32_t value;

	memcpy(&value, src, sizeof(value));
	return ntohl(value);
}

static void encode_version(unsigned char *data, size_t len, uint32_t magic,
			   uint32_t version, const uuid_t backend_uuid,
			   const uuid_t root_uuid)
{
	put_u32(data, magic);
	put_u32(data + 4, version);
	memcpy(data + 8, backend_uuid, sizeof(uuid_t));
	memcpy(data + 24, root_uuid, sizeof(uuid_t));
	put_u32(data + len - 4, record_crc(data, len - 4));
}

static void encode(unsigned char *data, size_t len, uint32_t magic,
		   const uuid_t backend_uuid, const uuid_t root_uuid)
{
	encode_version(data, len, magic, ID_VERSION, backend_uuid, root_uuid);
}

static int read_record_version(int dirfd, const char *name,
			       unsigned char *data, size_t len,
			       uint32_t magic, bool allow_v2,
			       uint32_t *version)
{
	struct stat st;
	unsigned char extra;
	uint32_t decoded_version = 0;
	size_t offset = 0;
	ssize_t n;
	int ret = 0;
	int fd = openat(dirfd, name,
			O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);

	if (fd < 0)
		return -errno;
	if (fstat(fd, &st)) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(st.st_mode) || st.st_size != (off_t)len) {
		ret = -EBADMSG;
		goto out;
	}
	while (offset < len) {
		n = reffs_root_identity_read_record(fd, data + offset,
						      len - offset);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = n < 0 ? -errno : -EBADMSG;
			goto out;
		}
		offset += (size_t)n;
	}
	do {
		n = reffs_root_identity_read_record(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n != 0) {
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	decoded_version = get_u32(data + 4);

	if (get_u32(data) != magic ||
	    (decoded_version != ID_VERSION &&
	     (!allow_v2 || decoded_version != ID_CANDIDATE_VERSION)) ||
	    get_u32(data + len - 4) != record_crc(data, len - 4))
		ret = -EBADMSG;
	else if (uuid_is_null(data + 8) || uuid_is_null(data + 24))
		ret = -EBADMSG;
out:
	if (close(fd) && !ret)
		ret = -errno;
	if (!ret && version)
		*version = decoded_version;
	return ret;
}

static int read_record(int dirfd, const char *name, unsigned char *data,
		       size_t len, uint32_t magic)
{
	return read_record_version(dirfd, name, data, len, magic, false, NULL);
}

/* Publish a fully synchronized immutable file. A hard link supplies
 * no-replace atomicity on systems without renameat2(RENAME_NOREPLACE). */
static int publish_record(int dirfd, const char *name,
			  const unsigned char *data, size_t len)
{
	char temporary[80];
	size_t offset = 0;
	int fd, ret = 0;

	if (snprintf(temporary, sizeof(temporary), ".%s.tmp.%ld", name,
		     (long)getpid()) >= (int)sizeof(temporary))
		return -ENAMETOOLONG;
	fd = openat(dirfd, temporary,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (offset < len) {
		ssize_t n = write(fd, data + offset, len - offset);

		if (n <= 0) {
			ret = n < 0 ? -errno : -EIO;
			goto out;
		}
		offset += (size_t)n;
	}
	if (fsync(fd)) {
		ret = -errno;
		goto out;
	}
	if (linkat(dirfd, temporary, dirfd, name, 0)) {
		ret = -errno;
		goto out;
	}
out:
	if (close(fd) && !ret)
		ret = -errno;
	if (unlinkat(dirfd, temporary, 0) && !ret)
		ret = -errno;
	if (!ret && reffs_root_identity_sync_directory(dirfd))
		ret = -errno;
	return ret;
}

/* Offline format transition only. Once renameat() succeeds, a later error
 * leaves the new record in place: callers must inspect the pair, not retry. */
static int replace_record_v2(int dirfd, const char *name,
			     const unsigned char *data, size_t len)
{
	char temporary[80];
	size_t offset = 0;
	int fd, ret = 0;

	if (snprintf(temporary, sizeof(temporary), ".%s.v2.tmp.%ld", name,
		     (long)getpid()) >= (int)sizeof(temporary))
		return -ENAMETOOLONG;
	fd = openat(dirfd, temporary,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (offset < len) {
		ssize_t n = write(fd, data + offset, len - offset);

		if (n <= 0) {
			ret = n < 0 ? -errno : -EIO;
			goto out;
		}
		offset += (size_t)n;
	}
	if (reffs_root_identity_sync_v2_file(fd)) {
		ret = -errno;
		goto out;
	}
	if (close(fd)) {
		fd = -1;
		ret = -errno;
		goto out;
	}
	fd = -1;
	if (reffs_root_identity_replace_v2_record(dirfd, temporary, name)) {
		ret = -errno;
		goto out;
	}
	if (reffs_root_identity_sync_directory(dirfd))
		ret = -errno;
out:
	if (fd >= 0 && close(fd) && !ret)
		ret = -errno;
	if (ret && unlinkat(dirfd, temporary, 0) && errno != ENOENT)
		LOG("POSIX V2 root identity temporary cleanup failed: %d", errno);
	return ret;
}

static int directory_nonempty(int dirfd, bool *nonempty)
{
	DIR *dir;
	struct dirent *entry;
	int copy = dup(dirfd);

	if (copy < 0)
		return -errno;
	dir = fdopendir(copy);
	if (!dir) {
		close(copy);
		return -errno;
	}
	*nonempty = false;
	errno = 0;
	while ((entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) {
			*nonempty = true;
			break;
		}
	}
	int ret = !entry && errno ? -errno : 0;

	closedir(dir);
	return ret;
}

static int inventory_exists(const char *state_dir, bool *exists)
{
	DIR *dir;
	struct dirent *entry;

	*exists = false;
	if (!state_dir || !*state_dir)
		return 0;
	dir = opendir(state_dir);
	if (!dir)
		return errno == ENOENT ? 0 : -errno;
	errno = 0;
	while ((entry = readdir(dir)) != NULL) {
		if (!strncmp(entry->d_name, "ffv2-fixed-inventory-", 21) ||
		    !strncmp(entry->d_name, "ffv2-fixed-status-", 18) ||
		    !strcmp(entry->d_name, "superblocks.registry")) {
			*exists = true;
			break;
		}
	}
	int ret = !entry && errno ? -errno : 0;

	closedir(dir);
	return ret;
}

static int probe_pair(const char *backend_path, uuid_t backend_uuid,
		      uuid_t root_uuid, bool allow_v2, uint32_t *version,
		      enum reffs_root_identity_transition *transition)
{
	unsigned char backend[ID_LEN], root[ID_LEN];
	struct stat marker;
	uint32_t backend_version, root_version;
	enum reffs_root_identity_transition staged;
	int parent = -1, dirfd = -1, ret;

	if (!backend_path || !*backend_path || !backend_uuid || !root_uuid ||
	    (allow_v2 && !version && !transition))
		return -EINVAL;
	parent = open(backend_path,
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (parent < 0)
		return -errno;
	dirfd = openat(parent, ROOT_DIR,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dirfd < 0) {
		ret = -errno;
		goto out;
	}
	/* The existing publisher holds LOCK_EX on this same directory. A
	 * migration inventory cannot wait indefinitely for another owner.
	 */
	if (flock(dirfd, LOCK_SH | LOCK_NB)) {
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
		goto out;
	}
	ret = read_record_version(dirfd, ROOT_ID, root, sizeof(root), ROOT_MAGIC,
				  allow_v2, &root_version);
	if (ret == -ENOENT) {
		if (fstatat(dirfd, BACKEND_ID, &marker, AT_SYMLINK_NOFOLLOW) ==
		    0)
			ret = -EBADMSG;
		else if (errno != ENOENT)
			ret = -errno;
		goto out;
	}
	if (ret)
		goto out;
	ret = read_record_version(dirfd, BACKEND_ID, backend, sizeof(backend),
				  BACKEND_MAGIC, allow_v2, &backend_version);
	if (ret == -ENOENT)
		ret = -EBADMSG;
	if (ret)
		goto out;
	if (root_version != backend_version &&
	    (!transition || root_version != ID_VERSION ||
	     backend_version != ID_CANDIDATE_VERSION)) {
		ret = -EBADMSG;
		goto out;
	}
	staged = backend_version == ID_VERSION ?
			 REFFS_ROOT_IDENTITY_V1_PAIR :
		 root_version == ID_VERSION ?
			 REFFS_ROOT_IDENTITY_BACKEND_V2_ROOT_V1 :
			 REFFS_ROOT_IDENTITY_V2_PAIR;
	if (memcmp(root + 8, backend + 8, 2 * sizeof(uuid_t))) {
		ret = -EXDEV;
		goto out;
	}
out:
	if (dirfd >= 0 && close(dirfd) && !ret)
		ret = -errno;
	if (close(parent) && !ret)
		ret = -errno;
	if (!ret) {
		memcpy(backend_uuid, backend + 8, sizeof(uuid_t));
		memcpy(root_uuid, root + 24, sizeof(uuid_t));
		if (version)
			*version = root_version;
		if (transition)
			*transition = staged;
	}
	return ret;
}

int reffs_root_identity_probe(const char *backend_path, uuid_t backend_uuid,
			      uuid_t root_uuid)
{
	return probe_pair(backend_path, backend_uuid, root_uuid, false, NULL,
			  NULL);
}

int reffs_root_identity_probe_version(const char *backend_path,
				      uuid_t backend_uuid,
				      uuid_t root_uuid,
				      uint32_t *version)
{
	return probe_pair(backend_path, backend_uuid, root_uuid, true, version,
			  NULL);
}

int reffs_root_identity_probe_transition(
	const char *backend_path, uuid_t backend_uuid, uuid_t root_uuid,
	enum reffs_root_identity_transition *transition)
{
	if (!transition)
		return -EINVAL;
	return probe_pair(backend_path, backend_uuid, root_uuid, true, NULL,
			  transition);
}

int reffs_root_identity_plan_v2(
	const char *backend_path, struct reffs_root_identity_v2_plan *plan)
{
	struct reffs_root_identity_v2_plan staged;
	uuid_t backend_uuid, root_uuid;
	int ret;

	if (!plan)
		return -EINVAL;
	ret = probe_pair(backend_path, backend_uuid, root_uuid, false, NULL,
			 NULL);
	if (ret)
		return ret;
	encode_version(staged.backend, sizeof(staged.backend), BACKEND_MAGIC,
		       ID_CANDIDATE_VERSION, backend_uuid, root_uuid);
	encode_version(staged.root, sizeof(staged.root), ROOT_MAGIC,
		       ID_CANDIDATE_VERSION, backend_uuid, root_uuid);
	*plan = staged;
	return 0;
}

int reffs_root_identity_publish_v2_offline(
	const char *backend_path, const struct reffs_root_identity_v2_plan *plan)
{
	unsigned char backend[ID_LEN], root[ID_LEN];
	unsigned char expected_backend[ID_LEN], expected_root[ID_LEN];
	int parent = -1, dirfd = -1, ret;

	if (!backend_path || !*backend_path || !plan)
		return -EINVAL;
	parent = open(backend_path,
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (parent < 0)
		return -errno;
	dirfd = openat(parent, ROOT_DIR,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dirfd < 0) {
		ret = -errno;
		goto out;
	}
	if (flock(dirfd, LOCK_EX | LOCK_NB)) {
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
		goto out;
	}
	ret = read_record(dirfd, ROOT_ID, root, sizeof(root), ROOT_MAGIC);
	if (ret)
		goto out;
	ret = read_record(dirfd, BACKEND_ID, backend, sizeof(backend),
			  BACKEND_MAGIC);
	if (ret)
		goto out;
	if (memcmp(root + 8, backend + 8, 2 * sizeof(uuid_t))) {
		ret = -EXDEV;
		goto out;
	}
	encode_version(expected_backend, sizeof(expected_backend),
		       BACKEND_MAGIC, ID_CANDIDATE_VERSION,
		       backend + 8, root + 24);
	encode_version(expected_root, sizeof(expected_root), ROOT_MAGIC,
		       ID_CANDIDATE_VERSION, backend + 8, root + 24);
	if (memcmp(plan->backend, expected_backend, sizeof(expected_backend)) ||
	    memcmp(plan->root, expected_root, sizeof(expected_root))) {
		ret = -ESTALE;
		goto out;
	}
	ret = replace_record_v2(dirfd, BACKEND_ID, plan->backend,
				sizeof(plan->backend));
	if (!ret)
		ret = replace_record_v2(dirfd, ROOT_ID, plan->root,
					 sizeof(plan->root));
out:
	if (dirfd >= 0 && close(dirfd) && !ret)
		ret = -errno;
	if (close(parent) && !ret)
		ret = -errno;
	return ret;
}

static int root_identity_load_or_create(const char *backend_path,
				const char *state_dir, uuid_t root_uuid,
				int *held_dirfd)
{
	unsigned char backend[ID_LEN], root[ID_LEN];
	uuid_t backend_uuid, new_root;
	bool occupied, inventory;
	int parent = -1, dirfd = -1, ret;

	if (!backend_path || !*backend_path)
		return -EINVAL;
	parent = open(backend_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (parent < 0)
		return -errno;
	ret = inventory_exists(state_dir, &inventory);
	if (ret)
		goto out;
	if (mkdirat(parent, ROOT_DIR, 0755) && errno != EEXIST) {
		ret = -errno;
		goto out;
	}
	/* Persist the directory itself before storing identities inside it. */
	if (fsync(parent)) {
		ret = -errno;
		goto out;
	}
	dirfd = openat(parent, ROOT_DIR,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dirfd < 0) {
		ret = -errno;
		goto out;
	}
	if (flock(dirfd, LOCK_EX | (held_dirfd ? LOCK_NB : 0))) {
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
		goto out;
	}
	ret = read_record(dirfd, ROOT_ID, root, sizeof(root), ROOT_MAGIC);
	if (ret == 0) {
		ret = read_record(dirfd, BACKEND_ID, backend, sizeof(backend),
				  BACKEND_MAGIC);
		if (ret == -ENOENT)
			ret = -EBADMSG;
		if (!ret && memcmp(root + 8, backend + 8, 2 * sizeof(uuid_t)))
			ret = -EXDEV;
		/* A previous publisher may have failed after linkat(). The
		 * validated entries must be durable before this start exposes them. */
		if (!ret && reffs_root_identity_sync_directory(dirfd))
			ret = -errno;
		if (!ret)
			memcpy(root_uuid, root + 24, sizeof(uuid_t));
		goto out;
	}
	if (ret != -ENOENT)
		goto out;
	/* An interrupted two-record creation needs operator inspection; it
	 * cannot be mistaken for a pre-identity legacy backend. */
	struct stat marker;

	if (fstatat(dirfd, BACKEND_ID, &marker, AT_SYMLINK_NOFOLLOW) == 0) {
		ret = -EBADMSG;
		goto out;
	}
	if (errno != ENOENT) {
		ret = -errno;
		goto out;
	}
	ret = directory_nonempty(dirfd, &occupied);
	if (ret)
		goto out;
	if (occupied || inventory) {
		LOG("POSIX root identity missing on nonempty backend or fixed inventory: operator migration required");
		ret = -ESTALE;
		goto out;
	}
	uuid_generate(backend_uuid);
	uuid_generate(new_root);
	encode(backend, sizeof(backend), BACKEND_MAGIC, backend_uuid, new_root);
	ret = publish_record(dirfd, BACKEND_ID, backend, sizeof(backend));
	if (ret)
		goto out;
	encode(root, sizeof(root), ROOT_MAGIC, backend_uuid, new_root);
	ret = publish_record(dirfd, ROOT_ID, root, sizeof(root));
	if (!ret)
		uuid_copy(root_uuid, new_root);
out:
	if (ret && ret != -ESTALE)
		LOG("POSIX root identity refusal: %d", ret);
	if (!ret) {
		char uuid_text[37];

		uuid_unparse(root_uuid, uuid_text);
		LOG("Native POSIX root identity: %s", uuid_text);
	}
	if (parent >= 0 && close(parent) && !ret)
		ret = -errno;
	if (!ret && held_dirfd) {
		*held_dirfd = dirfd;
		dirfd = -1;
	}
	if (dirfd >= 0)
		close(dirfd);
	return ret;
}

int reffs_root_identity_load_or_create(const char *backend_path,
				       const char *state_dir, uuid_t root_uuid)
{
	return root_identity_load_or_create(backend_path, state_dir, root_uuid,
					    NULL);
}

int reffs_root_identity_load_or_create_held(const char *backend_path,
					    const char *state_dir,
					    uuid_t root_uuid, int *held_dirfd)
{
	if (!held_dirfd)
		return -EINVAL;
	return root_identity_load_or_create(backend_path, state_dir, root_uuid,
					    held_dirfd);
}

int reffs_root_identity_read_v2_at(int sb_dirfd, uuid_t backend_uuid,
				   uuid_t root_uuid)
{
	unsigned char backend[ID_LEN], root[ID_LEN];
	uint32_t backend_version, root_version;
	struct stat marker;
	int ret;

	if (sb_dirfd < 0 || !backend_uuid || !root_uuid)
		return -EINVAL;
	if (fstat(sb_dirfd, &marker))
		return -errno;
	if (!S_ISDIR(marker.st_mode))
		return -ENOTDIR;
	ret = read_record_version(sb_dirfd, ROOT_ID, root, sizeof(root),
				  ROOT_MAGIC, true, &root_version);
	if (ret == -ENOENT) {
		if (fstatat(sb_dirfd, BACKEND_ID, &marker,
			    AT_SYMLINK_NOFOLLOW) == 0)
			return -EBADMSG;
		return errno == ENOENT ? -ENOENT : -errno;
	}
	if (ret)
		return ret;
	ret = read_record_version(sb_dirfd, BACKEND_ID, backend,
				  sizeof(backend), BACKEND_MAGIC, true,
				  &backend_version);
	if (ret == -ENOENT)
		return -EBADMSG;
	if (ret)
		return ret;
	if (root_version != backend_version)
		return -EBADMSG;
	if (memcmp(root + 8, backend + 8, 2 * sizeof(uuid_t)))
		return -EXDEV;
	if (root_version != ID_CANDIDATE_VERSION)
		return -EAGAIN;
	memcpy(backend_uuid, backend + 8, sizeof(uuid_t));
	memcpy(root_uuid, root + 24, sizeof(uuid_t));
	return 0;
}

int reffs_root_identity_hold_v2_offline(const char *backend_path,
					  uuid_t backend_uuid,
					  uuid_t root_uuid,
					  int *held_dirfd)
{
	uuid_t local_backend, local_root;
	int parent = -1, dirfd = -1, ret;

	if (!backend_path || !*backend_path || !backend_uuid || !root_uuid ||
	    !held_dirfd)
		return -EINVAL;
	parent = open(backend_path,
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (parent < 0)
		return -errno;
	dirfd = openat(parent, ROOT_DIR,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (dirfd < 0) {
		ret = -errno;
		goto out;
	}
	if (flock(dirfd, LOCK_EX | LOCK_NB)) {
		ret = errno == EWOULDBLOCK ? -EBUSY : -errno;
		goto out;
	}
	ret = reffs_root_identity_read_v2_at(dirfd, local_backend, local_root);
out:
	if (parent >= 0 && close(parent) && !ret)
		ret = -errno;
	if (!ret) {
		memcpy(backend_uuid, local_backend, sizeof(uuid_t));
		memcpy(root_uuid, local_root, sizeof(uuid_t));
		*held_dirfd = dirfd;
		dirfd = -1;
	}
	if (dirfd >= 0)
		close(dirfd);
	return ret;
}
