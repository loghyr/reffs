/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "nfs4/v4_return_scope.h"

static const uint8_t magic[8] = { 'R', 'F', 'R', 'S', 'C', 'O', 'P', '4' };
static const uint8_t domain[] = "REFFS-V4-RETURN-SCOPE";

static bool nonzero(const uint8_t *id)
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool valid(const struct reffs_v4_return_scope *scope)
{
	return scope && nonzero(scope->store_id) && nonzero(scope->super_id) &&
	       nonzero(scope->state_id) && nonzero(scope->file_id) &&
	       scope->inode_no;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = value >> (24 - 8 * i);
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = value >> (56 - 8 * i);
}

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = (value << 8) | p[i];
	return value;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = (value << 8) | p[i];
	return value;
}

static int seal(const uint8_t bytes[88], uint8_t digest[32])
{
	uint8_t input[sizeof(domain) + 88];

	memcpy(input, domain, sizeof(domain));
	memcpy(input + sizeof(domain), bytes, 88);
	return SHA256(input, sizeof(input), digest) ? 0 : -EIO;
}

int reffs_v4_return_scope_encode(const struct reffs_v4_return_scope *scope,
				 uint8_t out[REFFS_V4_RETURN_SCOPE_LEN])
{
	uint8_t bytes[REFFS_V4_RETURN_SCOPE_LEN] = { 0 };
	int ret;

	if (!valid(scope) || !out)
		return -EINVAL;
	memcpy(bytes, magic, sizeof(magic));
	put_u32(bytes + 8, 4);
	put_u32(bytes + 12, REFFS_V4_RETURN_SCOPE_LEN);
	memcpy(bytes + 16, scope->store_id, 16);
	memcpy(bytes + 32, scope->super_id, 16);
	memcpy(bytes + 48, scope->state_id, 16);
	memcpy(bytes + 64, scope->file_id, 16);
	put_u64(bytes + 80, scope->inode_no);
	ret = seal(bytes, bytes + 88);
	if (!ret)
		memcpy(out, bytes, sizeof(bytes));
	return ret;
}

int reffs_v4_return_scope_decode(const uint8_t *bytes, size_t length,
				 struct reffs_v4_return_scope *scope)
{
	struct reffs_v4_return_scope decoded;
	uint8_t digest[32];

	if (!bytes || !scope || length != REFFS_V4_RETURN_SCOPE_LEN)
		return -EINVAL;
	if (memcmp(bytes, magic, sizeof(magic)) || get_u32(bytes + 8) != 4 ||
	    get_u32(bytes + 12) != REFFS_V4_RETURN_SCOPE_LEN ||
	    seal(bytes, digest) || CRYPTO_memcmp(digest, bytes + 88, 32))
		return -EBADMSG;
	memcpy(decoded.store_id, bytes + 16, 16);
	memcpy(decoded.super_id, bytes + 32, 16);
	memcpy(decoded.state_id, bytes + 48, 16);
	memcpy(decoded.file_id, bytes + 64, 16);
	decoded.inode_no = get_u64(bytes + 80);
	if (!valid(&decoded))
		return -EBADMSG;
	*scope = decoded;
	return 0;
}

__attribute__((weak)) int reffs_v4_return_scope_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_return_scope_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static int read_bytes(int dirfd, uint8_t bytes[REFFS_V4_RETURN_SCOPE_LEN])
{
	struct stat before, after;
	uint8_t extra;
	size_t done = 0;
	int fd, ret = 0;

	fd = openat(dirfd, REFFS_V4_RETURN_SCOPE_NAME,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before)) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size != REFFS_V4_RETURN_SCOPE_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	while (done < REFFS_V4_RETURN_SCOPE_LEN) {
		ssize_t n = read(fd, bytes + done,
				 REFFS_V4_RETURN_SCOPE_LEN - done);

		if (n > 0) {
			done += n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	do {
		ret = read(fd, &extra, 1);
	} while (ret < 0 && errno == EINTR);
	if (ret != 0) {
		ret = ret < 0 ? -errno : -EBADMSG;
		goto out;
	}
	if (fstat(fd, &after))
		ret = -errno;
	else if (before.st_dev != after.st_dev ||
		 before.st_ino != after.st_ino ||
		 before.st_size != after.st_size)
		ret = -EBADMSG;
out:
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

int reffs_v4_return_scope_read_at(int dirfd, const uint8_t store_id[16],
				  const uint8_t super_id[16],
				  const uint8_t *expected_state_id,
				  const uint8_t file_id[16], uint64_t inode_no,
				  struct reffs_v4_return_scope *scope)
{
	struct reffs_v4_return_scope decoded;
	uint8_t bytes[REFFS_V4_RETURN_SCOPE_LEN];
	int ret;

	if (dirfd < 0 || !store_id || !super_id || !file_id || !inode_no ||
	    !scope)
		return -EINVAL;
	ret = read_bytes(dirfd, bytes);
	if (ret)
		return ret;
	ret = reffs_v4_return_scope_decode(bytes, sizeof(bytes), &decoded);
	if (ret)
		return ret;
	if (memcmp(decoded.store_id, store_id, 16) ||
	    memcmp(decoded.super_id, super_id, 16) ||
	    memcmp(decoded.file_id, file_id, 16) ||
	    decoded.inode_no != inode_no ||
	    (expected_state_id &&
	     memcmp(decoded.state_id, expected_state_id, 16)))
		return -EXDEV;
	*scope = decoded;
	return 0;
}

static bool temp_valid(const char *name)
{
	return name && name[0] == '.' && name[1] && strcmp(name, "..") &&
	       strnlen(name, 256) < 256 && !strchr(name, '/');
}

int reffs_v4_return_scope_publish_at(int dirfd, const char *temp_name,
				     const struct reffs_v4_return_scope *scope,
				     bool *linked)
{
	uint8_t bytes[REFFS_V4_RETURN_SCOPE_LEN], existing[sizeof(bytes)];
	struct stat found;
	size_t done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !temp_valid(temp_name) || !linked)
		return -EINVAL;
	ret = reffs_v4_return_scope_encode(scope, bytes);
	if (ret)
		return ret;
	if (!fstatat(dirfd, REFFS_V4_RETURN_SCOPE_NAME, &found,
		     AT_SYMLINK_NOFOLLOW)) {
		ret = read_bytes(dirfd, existing);
		if (ret)
			return ret;
		if (memcmp(existing, bytes, sizeof(bytes)))
			return -EEXIST;
		fd = openat(dirfd, REFFS_V4_RETURN_SCOPE_NAME,
			    O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
		if (fd < 0)
			return -errno;
		ret = reffs_v4_return_scope_sync_file(fd) ? -errno : 0;
		if (close(fd) && !ret)
			ret = -errno;
		if (ret)
			return ret;
		return reffs_v4_return_scope_sync_directory(dirfd) ? -errno : 0;
	}
	if (errno != ENOENT)
		return -errno;
	fd = openat(dirfd, temp_name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (done < sizeof(bytes)) {
		ssize_t n = write(fd, bytes + done, sizeof(bytes) - done);

		if (n > 0) {
			done += n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		goto out;
	}
	ret = reffs_v4_return_scope_sync_file(fd) ? -errno : 0;
out:
	if (close(fd) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (linkat(dirfd, temp_name, dirfd, REFFS_V4_RETURN_SCOPE_NAME, 0))
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0))
		return -errno;
	return reffs_v4_return_scope_sync_directory(dirfd) ? -errno : 0;
}
