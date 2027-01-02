/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>

#include "reffs/log.h"
#include "reffs/posix_shims.h"
#include "reffs/server_persist.h"
#include "reffs/v4_native_binding.h"

#define SERVER_STATE_FILE "server_state"

__attribute__((weak)) int reffs_server_persist_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

__attribute__((weak)) ssize_t reffs_server_persist_read_record(int fd,
							       void *buf,
							       size_t len)
{
	return read(fd, buf, len);
}

__attribute__((weak)) ssize_t reffs_server_persist_write_record(int fd,
								const void *buf,
								size_t len)
{
	return write(fd, buf, len);
}

static int make_state_path(char *buf, size_t bufsz, const char *dir,
			   const char *file)
{
	if (snprintf(buf, bufsz, "%s/%s", dir, file) >= (int)bufsz) {
		LOG("make_state_path: path too long: %s/%s", dir, file);
		return -ENAMETOOLONG;
	}
	return 0;
}

int server_persist_refuse_v4_binding(const char *dir)
{
	struct stat marker;
	int dirfd, ret;

	if (!dir || !*dir)
		return 0;
	dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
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

int server_persist_load(const char *dir, struct server_persistent_state *sps)
{
	struct server_persistent_state staged;
	struct stat before, after;
	char path[PATH_MAX];
	uint8_t extra;
	size_t done = 0;
	int fd;
	ssize_t n;
	int ret = 0;

	if (!dir)
		return -ENOENT;
	if (!sps)
		return -EINVAL;

	ret = make_state_path(path, sizeof(path), dir, SERVER_STATE_FILE);
	if (ret)
		return ret;

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0) {
		if (errno == ENOENT)
			return -ENOENT;
		LOG("server_persist_load: open(%s): %m", path);
		return -errno;
	}

	if (fstat(fd, &before)) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size != (off_t)sizeof(staged)) {
		ret = -EINVAL;
		goto out;
	}
	while (done < sizeof(staged)) {
		n = reffs_server_persist_read_record(
			fd, (uint8_t *)&staged + done, sizeof(staged) - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = n < 0 ? -errno : -EINVAL;
			goto out;
		}
		done += (size_t)n;
	}
	do {
		n = reffs_server_persist_read_record(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n != 0) {
		ret = n < 0 ? -errno : -EINVAL;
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
	    before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) {
		ret = -EINVAL;
		goto out;
	}
	if (staged.sps_magic != REFFS_SERVER_STATE_MAGIC) {
		LOG("server_persist_load: bad magic 0x%08x in %s",
		    staged.sps_magic, path);
		ret = -EINVAL;
		goto out;
	}
	if (staged.sps_version != REFFS_SERVER_STATE_VERSION) {
		LOG("server_persist_load: unknown version %u in %s",
		    staged.sps_version, path);
		ret = -EINVAL;
		goto out;
	}
out:
	if (close(fd) && !ret)
		ret = -errno;
	if (!ret)
		*sps = staged;
	return ret;
}

int server_persist_save(const char *dir,
			const struct server_persistent_state *sps)
{
	char path[PATH_MAX];
	char tmp[PATH_MAX];
	size_t done = 0;
	int fd;
	ssize_t n;
	int ret = 0;

	if (!dir)
		return -ENOENT;

	ret = server_persist_refuse_v4_binding(dir);
	if (ret)
		return ret;

	ret = make_state_path(path, sizeof(path), dir, SERVER_STATE_FILE);
	if (ret)
		return ret;

	/*
         * Write to a temp file alongside the target, then rename into
         * place.  This avoids leaving a half-written record if we crash
         * mid-write -- rename is atomic on POSIX for same-filesystem ops.
         *
         * Disambiguate the .tmp filename per call so concurrent
         * EXCHANGE_IDs (each calling server_alloc_client_slot ->
         * server_state_save) do not race on a single fixed name.
         * Without this, two callers can both open(O_TRUNC) the same
         * .tmp, the first rename consumes the file, and the second
         * rename returns ENOENT -- which fails slot allocation,
         * which fails EXCHANGE_ID, which the chunk-collision harness
         * surfaced under N=4 contention.
         */
	static _Atomic uint64_t s_persist_seq = 0;
	uint64_t seq = atomic_fetch_add_explicit(&s_persist_seq, 1,
						 memory_order_relaxed);

	if (snprintf(tmp, sizeof(tmp), "%s.tmp.%u.%" PRIu64, path,
		     (unsigned)getpid(), seq) >= (int)sizeof(tmp)) {
		LOG("server_persist_save: path too long: %s", path);
		return -ENAMETOOLONG;
	}

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		LOG("server_persist_save: open(%s): %m", tmp);
		return -errno;
	}

	while (done < sizeof(*sps)) {
		n = reffs_server_persist_write_record(
			fd, (const uint8_t *)sps + done, sizeof(*sps) - done);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = n < 0 ? -errno : -EIO;
			LOG("server_persist_save: write(%s) stopped at %zu/%zu",
			    tmp, done, sizeof(*sps));
			goto err_close;
		}
		done += (size_t)n;
	}

	if (reffs_fdatasync(fd)) {
		LOG("server_persist_save: fdatasync(%s): %m", tmp);
		ret = -errno;
		goto err_close;
	}

	close(fd);
	fd = -1;

	if (rename(tmp, path)) {
		LOG("server_persist_save: rename(%s, %s): %m", tmp, path);
		ret = -errno;
		goto err_unlink;
	}
	/* The renamed counter must survive a crash before a client slot or
	 * boot sequence derived from it can be returned to a caller. */
	int dirfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

	if (dirfd < 0)
		return -errno;
	if (reffs_server_persist_sync_directory(dirfd))
		ret = -errno;
	if (close(dirfd) && !ret)
		ret = -errno;
	if (ret)
		return ret;

	return 0;

err_close:
	close(fd);
err_unlink:
	unlink(tmp);
	return ret;
}
