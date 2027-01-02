/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/root_identity.h"
#include "reffs/super_block.h"
#include "reffs/v4_native_binding.h"
#include "reffs/v4_retained_root_file.h"

static const uint8_t binding_magic[8] = {
	'R', 'F', 'B', 'I', 'N', 'D', 'V', '4'
};
static const uint8_t binding_domain[] = "REFFS-V4-NATIVE-BINDING";

__attribute__((weak)) int reffs_v4_native_binding_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_native_binding_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

__attribute__((weak)) int reffs_v4_native_binding_replace(int dirfd,
							  const char *temporary)
{
	return renameat(dirfd, temporary, dirfd, REFFS_V4_NATIVE_BINDING_NAME);
}

static bool nonzero_id(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static void put_u16(uint8_t *p, uint16_t value)
{
	p[0] = value >> 8;
	p[1] = value;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = value >> (24 - i * 8);
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = value >> (56 - i * 8);
}

static uint16_t get_u16(const uint8_t *p)
{
	return (uint16_t)p[0] << 8 | p[1];
}

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = value << 8 | p[i];
	return value;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | p[i];
	return value;
}

static bool binding_valid(const struct reffs_v4_native_binding *record)
{
	return nonzero_id(record->store_id) && nonzero_id(record->super_id) &&
	       nonzero_id(record->state_id) && record->revision &&
	       (record->phase == REFFS_V4_NATIVE_PREPARING ||
		record->phase == REFFS_V4_NATIVE_ENABLED);
}

static int seal(const uint8_t bytes[80], uint8_t digest[32])
{
	uint8_t input[sizeof(binding_domain) + 80];

	memcpy(input, binding_domain, sizeof(binding_domain));
	memcpy(input + sizeof(binding_domain), bytes, 80);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_native_binding_encode(const struct reffs_v4_native_binding *record,
				   uint8_t out[REFFS_V4_NATIVE_BINDING_LEN])
{
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN] = { 0 };
	int ret;

	if (!record || !out || !binding_valid(record))
		return -EINVAL;
	memcpy(bytes, binding_magic, sizeof(binding_magic));
	put_u16(bytes + 8, 4);
	put_u16(bytes + 10, record->phase);
	put_u32(bytes + 12, REFFS_V4_NATIVE_BINDING_LEN);
	memcpy(bytes + 16, record->store_id, 16);
	memcpy(bytes + 32, record->super_id, 16);
	memcpy(bytes + 48, record->state_id, 16);
	put_u64(bytes + 64, record->revision);
	ret = seal(bytes, bytes + 80);
	if (ret)
		return ret;
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_native_binding_decode(const uint8_t *bytes, size_t length,
				   struct reffs_v4_native_binding *record)
{
	struct reffs_v4_native_binding decoded = { 0 };
	uint8_t digest[SHA256_DIGEST_LENGTH];

	if (!bytes || !record || length != REFFS_V4_NATIVE_BINDING_LEN)
		return -EINVAL;
	if (memcmp(bytes, binding_magic, sizeof(binding_magic)) ||
	    get_u16(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != REFFS_V4_NATIVE_BINDING_LEN ||
	    get_u64(bytes + 72))
		return -EBADMSG;
	if (seal(bytes, digest) ||
	    CRYPTO_memcmp(digest, bytes + 80, sizeof(digest)))
		return -EBADMSG;
	memcpy(decoded.store_id, bytes + 16, 16);
	memcpy(decoded.super_id, bytes + 32, 16);
	memcpy(decoded.state_id, bytes + 48, 16);
	decoded.revision = get_u64(bytes + 64);
	decoded.phase = get_u16(bytes + 10);
	if (!binding_valid(&decoded))
		return -EBADMSG;
	*record = decoded;
	return 0;
}

static int checked_root_ids(const char *backend_path, int root_dirfd,
			    uint8_t store_id[16], uint8_t super_id[16])
{
	enum reffs_root_identity_transition transition;
	uuid_t backend, root;
	int ret;

	if (root_dirfd >= 0) {
		struct stat supplied, expected;
		int parent, expected_fd;

		parent = open(backend_path,
			      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		if (parent < 0)
			return -errno;
		expected_fd =
			openat(parent, "sb_1",
			       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
		ret = expected_fd < 0 ? -errno : 0;
		if (close(parent) && !ret)
			ret = -errno;
		if (ret) {
			if (expected_fd >= 0)
				close(expected_fd);
			return ret;
		}
		if (fstat(root_dirfd, &supplied) ||
		    fstat(expected_fd, &expected))
			ret = -errno;
		else if (!S_ISDIR(supplied.st_mode) ||
			 supplied.st_dev != expected.st_dev ||
			 supplied.st_ino != expected.st_ino)
			ret = -EXDEV;
		if (close(expected_fd) && !ret)
			ret = -errno;
		if (ret)
			return ret;
		ret = reffs_root_identity_read_v2_at(root_dirfd, backend, root);
		if (ret)
			return ret;
		memcpy(store_id, backend, 16);
		memcpy(super_id, root, 16);
		return 0;
	}
	ret = reffs_root_identity_probe_transition(backend_path, backend, root,
						   &transition);
	if (ret)
		return ret;
	if (transition != REFFS_ROOT_IDENTITY_V2_PAIR)
		return -EBADMSG;
	memcpy(store_id, backend, 16);
	memcpy(super_id, root, 16);
	return 0;
}

static int read_exact_at(int dirfd, const char *name,
			 uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN])
{
	struct stat before, after;
	uint8_t extra;
	size_t done = 0;
	int fd, ret = 0;

	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before)) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size != REFFS_V4_NATIVE_BINDING_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	while (done < REFFS_V4_NATIVE_BINDING_LEN) {
		ssize_t n = read(fd, bytes + done,
				 REFFS_V4_NATIVE_BINDING_LEN - done);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	ssize_t n;
	do {
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n != 0) {
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	if (fstat(fd, &after)) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size ||
	    before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
	    before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
	    before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
	    before.st_ctim.tv_nsec != after.st_ctim.tv_nsec)
		ret = -EBADMSG;
out:
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

static int native_binding_read(const char *backend_path, int root_dirfd,
			       int state_dirfd,
			       struct reffs_v4_native_binding *record)
{
	struct reffs_v4_native_binding decoded;
	uint8_t store_id[16], super_id[16];
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];
	struct stat st;
	int ret;

	if (!backend_path || !*backend_path || state_dirfd < 0 || !record)
		return -EINVAL;
	if (fstat(state_dirfd, &st))
		return -errno;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	ret = checked_root_ids(backend_path, root_dirfd, store_id, super_id);
	if (ret)
		return ret;
	ret = read_exact_at(state_dirfd, REFFS_V4_NATIVE_BINDING_NAME, bytes);
	if (ret)
		return ret;
	ret = reffs_v4_native_binding_decode(bytes, sizeof(bytes), &decoded);
	if (ret)
		return ret;
	if (memcmp(decoded.store_id, store_id, 16) ||
	    memcmp(decoded.super_id, super_id, 16))
		return -EXDEV;
	*record = decoded;
	return 0;
}

int reffs_v4_native_binding_read_at(const char *backend_path, int state_dirfd,
				    struct reffs_v4_native_binding *record)
{
	return native_binding_read(backend_path, -1, state_dirfd, record);
}

int reffs_v4_native_binding_read_held_at(const char *backend_path,
					 int root_dirfd, int state_dirfd,
					 struct reffs_v4_native_binding *record)
{
	if (root_dirfd < 0)
		return -EINVAL;
	return native_binding_read(backend_path, root_dirfd, state_dirfd,
				   record);
}

static int
native_binding_inspect_empty(const char *backend_path, int root_dirfd,
			     int state_dirfd, int inode_dirfd,
			     const char *inode_name, uint64_t inode_no,
			     struct reffs_v4_native_binding *binding_result,
			     struct reffs_v4_inode_record *inode_result)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_native_binding binding;
	struct reffs_v4_inode_record inode;
	int ret;

	if (!backend_path || state_dirfd < 0 || inode_dirfd < 0 ||
	    !inode_name || !inode_no || !binding_result || !inode_result)
		return -EINVAL;
	ret = native_binding_read(backend_path, root_dirfd, state_dirfd,
				  &binding);
	if (ret)
		return ret;
	if (binding.phase != REFFS_V4_NATIVE_ENABLED)
		return -EAGAIN;
	ret = reffs_v4_retained_root_select_at(inode_dirfd, inode_name,
					       binding.store_id,
					       binding.super_id, inode_no, 0,
					       &inode, &manifest);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_ENABLED)
		ret = -EAGAIN;
	else if (manifest->count || manifest->high_water)
		ret = -EBADMSG;
	if (!ret) {
		*binding_result = binding;
		*inode_result = inode;
	}
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}

int reffs_v4_native_binding_inspect_empty_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result)
{
	return native_binding_inspect_empty(backend_path, -1, state_dirfd,
					    inode_dirfd, inode_name, inode_no,
					    binding_result, inode_result);
}

int reffs_v4_native_binding_inspect_empty_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result)
{
	if (root_dirfd < 0)
		return -EINVAL;
	return native_binding_inspect_empty(backend_path, root_dirfd,
					    state_dirfd, inode_dirfd,
					    inode_name, inode_no,
					    binding_result, inode_result);
}

int reffs_v4_native_binding_inspect_empty_held_state_at(
	const char *backend_path, int root_dirfd, const char *state_path,
	int state_dirfd, int inode_dirfd, const char *inode_name,
	uint64_t inode_no, struct reffs_v4_native_binding *binding_result,
	struct reffs_v4_inode_record *inode_result)
{
	struct stat selected, held;
	int fd, ret = 0;

	if (!state_path || !*state_path || state_dirfd < 0)
		return -EINVAL;
	fd = open(state_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &selected) || fstat(state_dirfd, &held))
		ret = -errno;
	else if (!S_ISDIR(held.st_mode) || selected.st_dev != held.st_dev ||
		 selected.st_ino != held.st_ino)
		ret = -EXDEV;
	if (close(fd) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	return reffs_v4_native_binding_inspect_empty_held_at(
		backend_path, root_dirfd, state_dirfd, inode_dirfd, inode_name,
		inode_no, binding_result, inode_result);
}

static int same_directory(int first, int second)
{
	struct stat a, b;

	if (fstat(first, &a) || fstat(second, &b))
		return -errno;
	if (!S_ISDIR(a.st_mode) || !S_ISDIR(b.st_mode))
		return -ENOTDIR;
	return a.st_dev == b.st_dev && a.st_ino == b.st_ino ? 0 : -EXDEV;
}

int reffs_v4_native_root_owner_recheck(
	const struct reffs_v4_native_root_owner *owner,
	const char *backend_path, const char *state_path)
{
	int backend = -1, root = -1, state = -1, ret;

	if (!owner || !backend_path || !*backend_path || !state_path ||
	    !*state_path || owner->backend_dirfd < 0 || owner->root_dirfd < 0 ||
	    owner->state_dirfd < 0)
		return -EINVAL;
	backend = open(backend_path,
		       O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (backend < 0)
		return -errno;
	ret = same_directory(backend, owner->backend_dirfd);
	if (ret)
		goto out;
	root = openat(backend, "sb_1",
		      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (root < 0) {
		ret = -errno;
		goto out;
	}
	ret = same_directory(root, owner->root_dirfd);
	if (ret)
		goto out;
	state = open(state_path,
		     O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (state < 0) {
		ret = -errno;
		goto out;
	}
	ret = same_directory(state, owner->state_dirfd);
out:
	if (state >= 0 && close(state) && !ret)
		ret = -errno;
	if (root >= 0 && close(root) && !ret)
		ret = -errno;
	if (close(backend) && !ret)
		ret = -errno;
	return ret;
}

int reffs_v4_native_root_owner_open_empty(
	const char *backend_path, const char *state_path,
	const char *inode_name, uint64_t inode_no,
	struct reffs_v4_native_root_owner *owner)
{
	struct reffs_v4_native_root_owner held = { .backend_dirfd = -1,
						   .root_dirfd = -1,
						   .state_dirfd = -1 };
	uuid_t backend_id, root_id;
	int ret;

	if (!owner || !backend_path || !*backend_path || !state_path ||
	    !*state_path || !inode_name || !*inode_name)
		return -EINVAL;
	ret = reffs_root_identity_hold_v2_offline(backend_path, backend_id,
						  root_id, &held.root_dirfd);
	if (ret)
		return ret;
	held.backend_dirfd = open(backend_path, O_RDONLY | O_DIRECTORY |
							O_CLOEXEC | O_NOFOLLOW);
	if (held.backend_dirfd < 0) {
		ret = -errno;
		goto out;
	}
	held.state_dirfd = open(state_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC |
						    O_NOFOLLOW);
	if (held.state_dirfd < 0) {
		ret = -errno;
		goto out;
	}
	ret = reffs_v4_native_root_owner_recheck(&held, backend_path,
						 state_path);
	if (ret)
		goto out;
	ret = reffs_v4_native_binding_inspect_empty_held_state_at(
		backend_path, held.root_dirfd, state_path, held.state_dirfd,
		held.state_dirfd, inode_name, inode_no, &held.binding,
		&held.inode);
	if (ret)
		goto out;
	if (memcmp(held.binding.store_id, backend_id, 16) ||
	    memcmp(held.binding.super_id, root_id, 16)) {
		ret = -EXDEV;
		goto out;
	}
	*owner = held;
	return 0;
out:
	if (held.state_dirfd >= 0)
		close(held.state_dirfd);
	if (held.backend_dirfd >= 0)
		close(held.backend_dirfd);
	if (held.root_dirfd >= 0)
		close(held.root_dirfd);
	return ret;
}

int reffs_v4_native_root_owner_open_store(
	const char *backend_path, const char *state_path,
	struct reffs_v4_native_root_owner *owner)
{
	struct reffs_v4_native_root_owner held = { .backend_dirfd = -1,
						   .root_dirfd = -1,
						   .state_dirfd = -1 };
	uuid_t store_id, super_id;
	int ret;

	if (!owner || !backend_path || !*backend_path || !state_path ||
	    !*state_path)
		return -EINVAL;
	ret = reffs_root_identity_hold_v2_offline(backend_path, store_id,
						  super_id, &held.root_dirfd);
	if (ret)
		return ret;
	held.backend_dirfd = open(backend_path, O_RDONLY | O_DIRECTORY |
							O_CLOEXEC | O_NOFOLLOW);
	if (held.backend_dirfd < 0) {
		ret = -errno;
		goto out;
	}
	held.state_dirfd = open(state_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC |
						    O_NOFOLLOW);
	if (held.state_dirfd < 0) {
		ret = -errno;
		goto out;
	}
	ret = reffs_v4_native_root_owner_recheck(&held, backend_path,
						 state_path);
	if (ret)
		goto out;
	ret = reffs_v4_native_binding_read_held_at(
		backend_path, held.root_dirfd, held.state_dirfd, &held.binding);
	if (ret)
		goto out;
	if (held.binding.phase != REFFS_V4_NATIVE_ENABLED) {
		ret = -EAGAIN;
		goto out;
	}
	if (memcmp(held.binding.store_id, store_id, 16) ||
	    memcmp(held.binding.super_id, super_id, 16)) {
		ret = -EXDEV;
		goto out;
	}
	ret = reffs_v4_native_root_owner_recheck(&held, backend_path,
						 state_path);
	if (ret)
		goto out;
	*owner = held;
	return 0;
out:
	if (held.state_dirfd >= 0)
		close(held.state_dirfd);
	if (held.backend_dirfd >= 0)
		close(held.backend_dirfd);
	if (held.root_dirfd >= 0)
		close(held.root_dirfd);
	return ret;
}

static int selected_local_superblock_check(const struct super_block *sb)
{
	if (!sb || !sb->sb_backend_path || !*sb->sb_backend_path)
		return -EINVAL;
	if (sb->sb_listener_id || sb->sb_proxy_binding ||
	    sb->sb_id != SUPER_BLOCK_ROOT_ID ||
	    sb->sb_storage_type != REFFS_STORAGE_POSIX ||
	    sb->sb_md_type != REFFS_MD_POSIX ||
	    sb->sb_data_type != REFFS_DATA_POSIX || !sb->sb_ops ||
	    sb->sb_ops->type != REFFS_STORAGE_POSIX)
		return -EOPNOTSUPP;
	return 0;
}

int reffs_v4_native_root_owner_match_superblock(
	const struct reffs_v4_native_root_owner *owner,
	const struct super_block *sb, const char *state_path)
{
	struct reffs_v4_native_binding current;
	int ret;

	if (!owner || !state_path || !*state_path)
		return -EINVAL;
	ret = selected_local_superblock_check(sb);
	if (ret)
		return ret;
	if (owner->binding.phase != REFFS_V4_NATIVE_ENABLED)
		return -EAGAIN;
	ret = reffs_v4_native_root_owner_recheck(owner, sb->sb_backend_path,
						 state_path);
	if (ret)
		return ret;
	ret = reffs_v4_native_binding_read_held_at(sb->sb_backend_path,
						   owner->root_dirfd,
						   owner->state_dirfd,
						   &current);
	if (ret)
		return ret;
	if (current.phase != REFFS_V4_NATIVE_ENABLED)
		return -EAGAIN;
	if (memcmp(current.store_id, owner->binding.store_id, 16) ||
	    memcmp(current.super_id, owner->binding.super_id, 16) ||
	    memcmp(current.state_id, owner->binding.state_id, 16) ||
	    current.revision != owner->binding.revision ||
	    memcmp(current.super_id, sb->sb_uuid, 16))
		return -EXDEV;
	return reffs_v4_native_root_owner_recheck(owner, sb->sb_backend_path,
						  state_path);
}

int reffs_v4_native_root_owner_open_selected(
	const struct super_block *sb, const char *state_path,
	struct reffs_v4_native_root_owner *owner)
{
	struct reffs_v4_native_root_owner held;
	int ret;

	if (!owner || !state_path || !*state_path)
		return -EINVAL;
	ret = selected_local_superblock_check(sb);
	if (ret)
		return ret;
	ret = reffs_v4_native_root_owner_open_store(sb->sb_backend_path,
						    state_path, &held);
	if (ret)
		return ret;
	ret = reffs_v4_native_root_owner_match_superblock(&held, sb,
							  state_path);
	if (ret) {
		reffs_v4_native_root_owner_close(&held);
		return ret;
	}
	*owner = held;
	return 0;
}

int reffs_v4_native_root_owner_close(struct reffs_v4_native_root_owner *owner)
{
	int ret = 0, close_ret;

	if (!owner || owner->backend_dirfd < 0 || owner->root_dirfd < 0 ||
	    owner->state_dirfd < 0)
		return -EINVAL;
	if (close(owner->state_dirfd))
		ret = -errno;
	owner->state_dirfd = -1;
	close_ret = close(owner->backend_dirfd);
	if (close_ret && !ret)
		ret = -errno;
	owner->backend_dirfd = -1;
	close_ret = close(owner->root_dirfd);
	if (close_ret && !ret)
		ret = -errno;
	owner->root_dirfd = -1;
	return ret;
}

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, NAME_MAX + 1) <= NAME_MAX && !strchr(name, '/');
}

static int write_full(int fd, const uint8_t *bytes, size_t length)
{
	size_t done = 0;

	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);

		if (n > 0) {
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? -errno : -EIO;
	}
	return 0;
}

static int
native_binding_publish_preparing(const char *backend_path, int root_dirfd,
				 int state_dirfd, const char *temp_name,
				 const struct reffs_v4_native_binding *record,
				 bool *linked)
{
	struct reffs_v4_native_binding existing;
	uint8_t store_id[16], super_id[16];
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];
	struct stat st;
	int fd = -1, ret;

	if (!backend_path || !*backend_path || state_dirfd < 0 ||
	    !basename_valid(temp_name) ||
	    !strcmp(temp_name, REFFS_V4_NATIVE_BINDING_NAME) || !record ||
	    !linked || record->phase != REFFS_V4_NATIVE_PREPARING ||
	    record->revision != 1)
		return -EINVAL;
	*linked = false;
	ret = reffs_v4_native_binding_encode(record, bytes);
	if (ret)
		return ret;
	ret = checked_root_ids(backend_path, root_dirfd, store_id, super_id);
	if (ret)
		return ret;
	if (memcmp(record->store_id, store_id, 16) ||
	    memcmp(record->super_id, super_id, 16))
		return -EXDEV;
	if (fstatat(state_dirfd, temp_name, &st, AT_SYMLINK_NOFOLLOW) == 0)
		return -EEXIST;
	if (errno != ENOENT)
		return -errno;
	ret = native_binding_read(backend_path, root_dirfd, state_dirfd,
				  &existing);
	if (!ret) {
		uint8_t existing_bytes[REFFS_V4_NATIVE_BINDING_LEN];

		ret = reffs_v4_native_binding_encode(&existing, existing_bytes);
		if (ret)
			return ret;
		if (memcmp(existing_bytes, bytes, sizeof(bytes)))
			return -EEXIST;
		*linked = true;
		fd = openat(state_dirfd, REFFS_V4_NATIVE_BINDING_NAME,
			    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0)
			return -errno;
		ret = reffs_v4_native_binding_sync_file(fd) ? -errno : 0;
		if (close(fd) && !ret)
			ret = -errno;
		if (!ret && reffs_v4_native_binding_sync_directory(state_dirfd))
			ret = -errno;
		return ret;
	}
	if (ret != -ENOENT)
		return ret;
	fd = openat(state_dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	ret = write_full(fd, bytes, sizeof(bytes));
	if (!ret && reffs_v4_native_binding_sync_file(fd))
		ret = -errno;
	if (close(fd) && !ret)
		ret = -errno;
	if (ret)
		goto remove_temp;
	if (linkat(state_dirfd, temp_name, state_dirfd,
		   REFFS_V4_NATIVE_BINDING_NAME, 0)) {
		ret = -errno;
		goto remove_temp;
	}
	*linked = true;
	if (unlinkat(state_dirfd, temp_name, 0))
		return -errno;
	if (reffs_v4_native_binding_sync_directory(state_dirfd))
		return -errno;
	ret = native_binding_read(backend_path, root_dirfd, state_dirfd,
				  &existing);
	if (ret)
		return ret;
	uint8_t existing_bytes[REFFS_V4_NATIVE_BINDING_LEN];

	ret = reffs_v4_native_binding_encode(&existing, existing_bytes);
	if (ret)
		return ret;
	return memcmp(existing_bytes, bytes, sizeof(bytes)) ? -EBADMSG : 0;
remove_temp:
	if (unlinkat(state_dirfd, temp_name, 0) && errno != ENOENT)
		return -errno;
	return ret;
}

int reffs_v4_native_binding_publish_preparing_at(
	const char *backend_path, int state_dirfd, const char *temp_name,
	const struct reffs_v4_native_binding *record, bool *linked)
{
	return native_binding_publish_preparing(backend_path, -1, state_dirfd,
						temp_name, record, linked);
}

int reffs_v4_native_binding_publish_preparing_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	const char *temp_name, const struct reffs_v4_native_binding *record,
	bool *linked)
{
	if (root_dirfd < 0)
		return -EINVAL;
	return native_binding_publish_preparing(backend_path, root_dirfd,
						state_dirfd, temp_name, record,
						linked);
}

struct empty_root_proof {
	uint8_t inode[REFFS_V4_INODE_MAX_LEN];
	uint8_t manifest[REFFS_V4_RETAINED_MANIFEST_HEADER +
			 REFFS_V4_RETAINED_MANIFEST_SEAL];
	size_t inode_length;
	size_t manifest_length;
};

static int snapshot_empty_root(int inode_dirfd, const char *inode_name,
			       uint64_t inode_no,
			       const struct reffs_v4_native_binding *binding,
			       struct empty_root_proof *proof)
{
	struct reffs_v4_retained_manifest *manifest = NULL;
	struct reffs_v4_inode_record inode;
	int ret;

	ret = reffs_v4_retained_root_select_at(inode_dirfd, inode_name,
					       binding->store_id,
					       binding->super_id, inode_no, 0,
					       &inode, &manifest);
	if (ret)
		return ret;
	if (inode.phase != REFFS_V4_INODE_ENABLED)
		ret = -EAGAIN;
	else if (manifest->count || manifest->high_water)
		ret = -EBADMSG;
	if (!ret)
		ret = reffs_v4_inode_encode(&inode, proof->inode,
					    sizeof(proof->inode),
					    &proof->inode_length);
	if (!ret)
		ret = reffs_v4_retained_manifest_encode(
			manifest, proof->manifest, sizeof(proof->manifest),
			&proof->manifest_length);
	reffs_v4_retained_manifest_free(manifest);
	return ret;
}

static bool same_empty_root(const struct empty_root_proof *a,
			    const struct empty_root_proof *b)
{
	return a->inode_length == b->inode_length &&
	       a->manifest_length == b->manifest_length &&
	       !memcmp(a->inode, b->inode, a->inode_length) &&
	       !memcmp(a->manifest, b->manifest, a->manifest_length);
}

static int sync_exact_temp(int dirfd, const char *name,
			   const uint8_t expected[REFFS_V4_NATIVE_BINDING_LEN])
{
	uint8_t bytes[REFFS_V4_NATIVE_BINDING_LEN];
	int fd, ret;

	ret = read_exact_at(dirfd, name, bytes);
	if (ret)
		return ret;
	if (memcmp(bytes, expected, sizeof(bytes)))
		return -EEXIST;
	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	ret = reffs_v4_native_binding_sync_file(fd) ? -errno : 0;
	if (close(fd) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	ret = read_exact_at(dirfd, name, bytes);
	if (ret)
		return ret;
	return memcmp(bytes, expected, sizeof(bytes)) ? -ESTALE : 0;
}

static int native_binding_enable_empty(const char *backend_path, int root_dirfd,
				       int state_dirfd, int inode_dirfd,
				       const char *inode_name,
				       uint64_t inode_no, const char *temp_name,
				       const uint8_t expected_state_id[16],
				       bool *enabled_visible)
{
	struct reffs_v4_native_binding before, fresh, enabled;
	struct empty_root_proof root_before = { 0 }, root_fresh = { 0 };
	uint8_t before_bytes[REFFS_V4_NATIVE_BINDING_LEN];
	uint8_t fresh_bytes[REFFS_V4_NATIVE_BINDING_LEN];
	uint8_t enabled_bytes[REFFS_V4_NATIVE_BINDING_LEN];
	int fd, ret;

	if (!backend_path || state_dirfd < 0 || inode_dirfd < 0 ||
	    !basename_valid(inode_name) || !basename_valid(temp_name) ||
	    !strcmp(inode_name, REFFS_V4_NATIVE_BINDING_NAME) ||
	    !strcmp(temp_name, REFFS_V4_NATIVE_BINDING_NAME) ||
	    !strcmp(temp_name, inode_name) || !strcmp(temp_name, "CURRENT") ||
	    !strncmp(temp_name, "manifest-", 9) || !inode_no ||
	    !expected_state_id || !enabled_visible)
		return -EINVAL;
	*enabled_visible = false;
	ret = native_binding_read(backend_path, root_dirfd, state_dirfd,
				  &before);
	if (ret)
		return ret;
	if (memcmp(before.state_id, expected_state_id, 16))
		return -EXDEV;
	if (before.phase == REFFS_V4_NATIVE_ENABLED) {
		if (before.revision != 2)
			return -EEXIST;
		ret = snapshot_empty_root(inode_dirfd, inode_name, inode_no,
					  &before, &root_before);
		if (ret)
			return ret;
		*enabled_visible = true;
		fd = openat(state_dirfd, REFFS_V4_NATIVE_BINDING_NAME,
			    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (fd < 0)
			return -errno;
		ret = reffs_v4_native_binding_sync_file(fd) ? -errno : 0;
		if (close(fd) && !ret)
			ret = -errno;
		if (!ret && reffs_v4_native_binding_sync_directory(state_dirfd))
			ret = -errno;
		return ret;
	}
	if (before.phase != REFFS_V4_NATIVE_PREPARING || before.revision != 1)
		return -EEXIST;
	ret = snapshot_empty_root(inode_dirfd, inode_name, inode_no, &before,
				  &root_before);
	if (ret)
		return ret;
	ret = reffs_v4_native_binding_encode(&before, before_bytes);
	if (ret)
		return ret;
	enabled = before;
	enabled.phase = REFFS_V4_NATIVE_ENABLED;
	enabled.revision = 2;
	ret = reffs_v4_native_binding_encode(&enabled, enabled_bytes);
	if (ret)
		return ret;
	fd = openat(state_dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0) {
		if (errno != EEXIST)
			return -errno;
		ret = sync_exact_temp(state_dirfd, temp_name, enabled_bytes);
	} else {
		ret = write_full(fd, enabled_bytes, sizeof(enabled_bytes));
		if (!ret && reffs_v4_native_binding_sync_file(fd))
			ret = -errno;
		if (close(fd) && !ret)
			ret = -errno;
	}
	if (ret)
		return ret; /* Retain uncertain temp bytes for explicit disposition. */
	ret = native_binding_read(backend_path, root_dirfd, state_dirfd,
				  &fresh);
	if (ret)
		return ret;
	ret = reffs_v4_native_binding_encode(&fresh, fresh_bytes);
	if (ret)
		return ret;
	if (memcmp(before_bytes, fresh_bytes, sizeof(before_bytes)))
		return -ESTALE;
	ret = snapshot_empty_root(inode_dirfd, inode_name, inode_no, &fresh,
				  &root_fresh);
	if (ret)
		return ret;
	if (!same_empty_root(&root_before, &root_fresh))
		return -ESTALE;
	if (reffs_v4_native_binding_replace(state_dirfd, temp_name))
		return -errno;
	*enabled_visible = true;
	if (reffs_v4_native_binding_sync_directory(state_dirfd))
		return -errno;
	ret = native_binding_inspect_empty(
		backend_path, root_dirfd, state_dirfd, inode_dirfd, inode_name,
		inode_no, &fresh, &(struct reffs_v4_inode_record){ 0 });
	if (ret)
		return ret;
	if (memcmp(fresh.state_id, expected_state_id, 16) ||
	    fresh.revision != 2)
		return -ESTALE;
	ret = snapshot_empty_root(inode_dirfd, inode_name, inode_no, &fresh,
				  &root_fresh);
	if (ret)
		return ret;
	return same_empty_root(&root_before, &root_fresh) ? 0 : -ESTALE;
}

int reffs_v4_native_binding_enable_empty_at(
	const char *backend_path, int state_dirfd, int inode_dirfd,
	const char *inode_name, uint64_t inode_no, const char *temp_name,
	const uint8_t expected_state_id[16], bool *enabled_visible)
{
	return native_binding_enable_empty(backend_path, -1, state_dirfd,
					   inode_dirfd, inode_name, inode_no,
					   temp_name, expected_state_id,
					   enabled_visible);
}

int reffs_v4_native_binding_enable_empty_held_at(
	const char *backend_path, int root_dirfd, int state_dirfd,
	int inode_dirfd, const char *inode_name, uint64_t inode_no,
	const char *temp_name, const uint8_t expected_state_id[16],
	bool *enabled_visible)
{
	if (root_dirfd < 0)
		return -EINVAL;
	return native_binding_enable_empty(backend_path, root_dirfd,
					   state_dirfd, inode_dirfd, inode_name,
					   inode_no, temp_name,
					   expected_state_id, enabled_visible);
}
