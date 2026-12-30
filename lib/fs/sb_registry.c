/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include "reffs/client_match.h"
#include "reffs/fs.h"
#include "reffs/rcu.h"
#include "reffs/log.h"
#include "reffs/layout_segment.h"
#include "reffs/posix_shims.h"
#include "reffs/sb_registry.h"
#include "reffs/super_block.h"
#include "reffs/dirent.h"

/* In-memory next-id counter, loaded from registry at startup. */
static uint32_t sb_next_id = SB_REGISTRY_FIRST_ID;
/* Serializes the shared temporary name and the persistent ID counter. */
static pthread_mutex_t sb_registry_mutex = PTHREAD_MUTEX_INITIALIZER;

__attribute__((weak)) int sb_registry_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

__attribute__((weak)) ssize_t sb_registry_write(int fd, const void *bytes,
						size_t length)
{
	return write(fd, bytes, length);
}

static int registry_write_full(int fd, const void *bytes, size_t length)
{
	const unsigned char *p = bytes;
	size_t done = 0;

	while (done < length) {
		ssize_t n = sb_registry_write(fd, p + done, length - done);

		if (n > 0) {
			if ((size_t)n > length - done)
				return -EIO;
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		return n < 0 ? -errno : -EIO;
	}
	return 0;
}

__attribute__((weak)) void sb_registry_after_count(void)
{
}

__attribute__((weak)) int sb_registry_load_client_rules(const char *state_dir,
							uint64_t sb_id,
							struct super_block *sb)
{
	return sb_client_rules_load(state_dir, sb_id, sb);
}

static bool registry_layout_policy_valid(uint32_t types, uint32_t checksum,
					const struct reffs_coding_spec *coding)
{
	const uint32_t known_types = SB_LAYOUT_FILE | SB_LAYOUT_FLEX_FILES |
				     SB_LAYOUT_FLEX_FILES_V2;

	return !(types & ~known_types) &&
	       checksum <= LAYOUT_CHECKSUM_ALG_BLAKE3 &&
	       super_block_default_coding_valid(coding);
}

/* A V1 writer must not replace a newer registry's startup exclusion marker.
 * This mutex covers this process only; migration still requires exclusive
 * ownership against older processes that do not perform this check. */
static int registry_v1_write_preflight(const char *path)
{
	struct sb_registry_header header;
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	int ret = 0;

	if (fd < 0)
		return errno == ENOENT ? 0 : -errno;
	ssize_t n = read(fd, &header, sizeof(header));

	if (n != sizeof(header))
		ret = n < 0 ? -errno : -EINVAL;
	else if (header.srh_magic != SB_REGISTRY_MAGIC ||
		 header.srh_version != SB_REGISTRY_VERSION)
		ret = -EINVAL;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

/* ------------------------------------------------------------------ */
/* Save                                                                */
/* ------------------------------------------------------------------ */

static int sb_registry_save_locked(const char *state_dir)
{
	struct cds_list_head *sb_list = super_block_list_head();
	struct super_block *sb;
	char path[PATH_MAX];
	char tmp[PATH_MAX];
	int fd = -1, dirfd;
	int ret = 0;

	if (!state_dir)
		return -EINVAL;

	if (snprintf(path, sizeof(path), "%s/%s", state_dir,
		     SB_REGISTRY_FILE) >= (int)sizeof(path))
		return -ENAMETOOLONG;
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;
	ret = registry_v1_write_preflight(path);
	if (ret)
		return ret;

	/*
	 * Two-pass: count under rcu_read_lock (no blocking), allocate
	 * outside, then populate under a second rcu_read_lock.
	 * No realloc/malloc inside the critical section.
	 */
	uint32_t count = 0;

	rcu_read_lock();
	cds_list_for_each_entry_rcu(sb, sb_list, sb_link) {
		if (sb->sb_listener_id == 0 &&
		    sb->sb_id != SUPER_BLOCK_ROOT_ID &&
		    sb->sb_lifecycle != SB_DESTROYED)
			count++;
	}
	rcu_read_unlock();
	sb_registry_after_count();

	struct sb_registry_entry *entries = NULL;
	uint32_t i = 0;
	bool overflow = false;
	bool duplicate_id = false;
	bool invalid_counts = false;
	bool invalid_path = false;
	bool invalid_id = false;
	bool invalid_policy = false;

	if (count > 0) {
		entries = calloc(count, sizeof(*entries));
		if (!entries)
			return -ENOMEM;
	}

	rcu_read_lock();
	cds_list_for_each_entry_rcu(sb, sb_list, sb_link) {
		if (sb->sb_listener_id != 0 ||
		    sb->sb_id == SUPER_BLOCK_ROOT_ID ||
		    sb->sb_lifecycle == SB_DESTROYED)
			continue;
		if (sb->sb_id < SB_REGISTRY_FIRST_ID) {
			invalid_id = true;
			break;
		}
		if (!registry_layout_policy_valid(sb->sb_layout_types,
						  sb->sb_checksum_algorithm,
						  &sb->sb_default_coding)) {
			invalid_policy = true;
			break;
		}
		if (sb->sb_nall_flavors > SB_REGISTRY_MAX_FLAVORS ||
		    sb->sb_ndstores > SB_REGISTRY_MAX_DSTORES) {
			invalid_counts = true;
			break;
		}
		if (!sb->sb_path ||
		    strnlen(sb->sb_path, SB_REGISTRY_MAX_PATH) >=
			SB_REGISTRY_MAX_PATH ||
		    (sb->sb_backend_path &&
		     strnlen(sb->sb_backend_path, SB_REGISTRY_MAX_PATH) >=
			SB_REGISTRY_MAX_PATH)) {
			invalid_path = true;
			break;
		}
		for (uint32_t j = 0; j < i; j++) {
			if (entries[j].sre_id == sb->sb_id) {
				duplicate_id = true;
				break;
			}
		}
		if (duplicate_id)
			break;
		if (i >= count) {
			overflow = true;
			break;
		}
		entries[i].sre_id = sb->sb_id;
		entries[i].sre_state = (uint32_t)sb->sb_lifecycle;
		entries[i].sre_storage_type =
			(uint32_t)sb->sb_storage_type;
		uuid_copy(entries[i].sre_uuid, sb->sb_uuid);
		if (sb->sb_path)
			strncpy(entries[i].sre_path, sb->sb_path,
				SB_REGISTRY_MAX_PATH - 1);
		if (sb->sb_backend_path)
			strncpy(entries[i].sre_backend_path,
					sb->sb_backend_path,
					SB_REGISTRY_MAX_PATH - 1);
		entries[i].sre_layout_types = sb->sb_layout_types;
		/* Persist the all-flavors union for human-readable display. */
		entries[i].sre_nflavors = sb->sb_nall_flavors;
		for (unsigned int f = 0; f < sb->sb_nall_flavors &&
					 f < SB_REGISTRY_MAX_FLAVORS;
		     f++)
			entries[i].sre_flavors[f] =
				(uint32_t)sb->sb_all_flavors[f];
		entries[i].sre_ndstores = sb->sb_ndstores;
		for (uint32_t d = 0;
		     d < sb->sb_ndstores && d < SB_REGISTRY_MAX_DSTORES;
		     d++)
			entries[i].sre_dstore_ids[d] =
				sb->sb_dstore_ids[d];
		entries[i].sre_stripe_unit = sb->sb_stripe_unit;
		entries[i].sre_checksum_algorithm =
			sb->sb_checksum_algorithm;
		entries[i].sre_default_coding = sb->sb_default_coding;
		i++;
	}
	rcu_read_unlock();
	if (invalid_policy) {
		free(entries);
		return -EINVAL;
	}
	if (invalid_id) {
		free(entries);
		return -EINVAL;
	}
	if (invalid_path) {
		free(entries);
		return -ENAMETOOLONG;
	}
	if (invalid_counts) {
		free(entries);
		return -EINVAL;
	}
	if (duplicate_id) {
		free(entries);
		return -EEXIST;
	}
	if (overflow) {
		free(entries);
		return -EAGAIN;
	}
	count = i; /* actual count (may be less if sb removed) */
	/* A manually attached or recovered native SB can be above the in-core
	 * allocator. Never publish a counter that could reissue its saved ID. */
	for (uint32_t j = 0; j < count; j++) {
		if (entries[j].sre_id >= UINT32_MAX) {
			free(entries);
			return -EOVERFLOW;
		}
		if (sb_next_id <= entries[j].sre_id)
			sb_next_id = (uint32_t)entries[j].sre_id + 1;
	}

	struct sb_registry_header hdr = {
		.srh_magic = SB_REGISTRY_MAGIC,
		.srh_version = SB_REGISTRY_VERSION,
		.srh_count = count,
		.srh_next_id = sb_next_id,
	};
	size_t entries_sz = count * sizeof(struct sb_registry_entry);

	/* Publish bytes and the new directory entry before reporting success. */
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) {
		ret = -errno;
		goto out;
	}

	ret = registry_write_full(fd, &hdr, sizeof(hdr));
	if (ret)
		goto err_close;

	if (entries_sz > 0) {
		ret = registry_write_full(fd, entries, entries_sz);
		if (ret)
			goto err_close;
	}

	if (reffs_fdatasync(fd)) {
		ret = -errno;
		goto err_close;
	}
	if (close(fd)) {
		ret = -errno;
		fd = -1;
		unlink(tmp);
		goto out;
	}
	fd = -1;

	if (rename(tmp, path)) {
		ret = -errno;
		unlink(tmp);
		goto out;
	}
	dirfd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dirfd < 0) {
		ret = -errno;
		goto out; /* rename succeeded; durability is uncertain */
	}
	if (sb_registry_sync_directory(dirfd))
		ret = -errno;
	if (close(dirfd) && !ret)
		ret = -errno;
	goto out;

err_close:
	close(fd);
	unlink(tmp);
out:
	free(entries);

	/*
	 * Save per-sb client rules after the main registry file.
	 * Snapshot sb_ids under rcu_read_lock (no blocking inside),
	 * then do file I/O outside the lock via native-scoped lookup.
	 * A child-file failure leaves the main registry visible, but the
	 * caller must not mistake the incomplete snapshot for a successful save.
	 */
	if (ret == 0) {
		/* Snapshot ids under rcu_read_lock; no I/O inside the lock. */
		uint64_t *ids = count ? calloc(count, sizeof(*ids)) : NULL;
		unsigned int nids = 0;
		bool overflow = false;

		if (count && !ids)
			return -ENOMEM;

		rcu_read_lock();
		cds_list_for_each_entry_rcu(sb, sb_list, sb_link) {
			if (sb->sb_listener_id != 0 ||
			    sb->sb_id == SUPER_BLOCK_ROOT_ID ||
			    sb->sb_lifecycle == SB_DESTROYED)
				continue;
			if (sb->sb_nclient_rules > 0) {
				if (nids == count) {
					overflow = true;
					break;
				}
				ids[nids++] = sb->sb_id;
			}
		}
		rcu_read_unlock();
		if (overflow)
			ret = -EOVERFLOW;

		for (unsigned int i = 0; !overflow && i < nids; i++) {
			struct super_block *found =
				super_block_find_for_listener(ids[i], 0);

			if (!found)
				continue;
			int cr = sb_client_rules_save(state_dir, found->sb_id,
						      found);
			if (cr)
				TRACE("sb_registry_save: client rules save failed for sb %lu: %d",
				      (unsigned long)found->sb_id, cr);
			if (cr && !ret)
				ret = cr;
			super_block_put(found);
		}
		free(ids);
	}

	return ret;
}

int sb_registry_save(const char *state_dir)
{
	int ret = pthread_mutex_lock(&sb_registry_mutex);

	if (ret)
		return -ret;
	ret = sb_registry_save_locked(state_dir);
	int unlock_error = pthread_mutex_unlock(&sb_registry_mutex);

	return ret ? ret : -unlock_error;
}

/* ------------------------------------------------------------------ */
/* Load                                                                */
/* ------------------------------------------------------------------ */

static bool sb_registry_same_native(const struct sb_registry_entry *entry,
				    const struct super_block *sb)
{
	const char *saved_backend = entry->sre_backend_path[0] ?
		entry->sre_backend_path : NULL;

	if (uuid_compare(entry->sre_uuid, sb->sb_uuid) ||
	    strcmp(entry->sre_path, sb->sb_path) ||
	    entry->sre_storage_type != (uint32_t)sb->sb_storage_type ||
	    !!saved_backend != !!sb->sb_backend_path)
		return false;
	return !saved_backend || !strcmp(saved_backend, sb->sb_backend_path);
}

int sb_registry_load(const char *state_dir)
{
	char path[PATH_MAX];
	int fd;
	ssize_t n;
	int ret = 0;

	if (!state_dir)
		return -EINVAL;

	if (snprintf(path, sizeof(path), "%s/%s", state_dir,
		     SB_REGISTRY_FILE) >= (int)sizeof(path))
		return -ENAMETOOLONG;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		if (errno == ENOENT)
			return -ENOENT;
		return -errno;
	}

	struct sb_registry_header hdr;

	n = read(fd, &hdr, sizeof(hdr));
	if (n != (ssize_t)sizeof(hdr)) {
		int read_error = (n < 0) ? -errno : -EINVAL;

		close(fd);
		return read_error;
	}

	if (hdr.srh_magic != SB_REGISTRY_MAGIC) {
		LOG("sb_registry_load: bad magic 0x%08x", hdr.srh_magic);
		close(fd);
		return -EINVAL;
	}
	if (hdr.srh_version != SB_REGISTRY_VERSION) {
		LOG("sb_registry_load: unknown version %u", hdr.srh_version);
		close(fd);
		return -EINVAL;
	}

	/* Sanity cap -- no deployment has thousands of exports. */
	if (hdr.srh_count > 4096) {
		LOG("sb_registry_load: unreasonable count %u", hdr.srh_count);
		close(fd);
		return -EINVAL;
	}

	size_t entries_sz = hdr.srh_count * sizeof(struct sb_registry_entry);
	struct sb_registry_entry *entries = hdr.srh_count ?
		calloc(hdr.srh_count, sizeof(*entries)) : NULL;

	if (hdr.srh_count && !entries) {
		close(fd);
		return -ENOMEM;
	}

	if (entries_sz) {
		n = read(fd, entries, entries_sz);
		if (n != (ssize_t)entries_sz) {
			int read_error = (n < 0) ? -errno : -EINVAL;

			close(fd);
			free(entries);
			return read_error;
		}
	}
	char trailing;

	n = read(fd, &trailing, sizeof(trailing));
	if (n != 0) {
		int read_error = (n < 0) ? -errno : -EINVAL;

		close(fd);
		free(entries);
		return read_error;
	}
	if (close(fd)) {
		ret = -errno;
		free(entries);
		return ret;
	}

	/* Validate the complete saved ID set before publishing a counter or SB.
	 * A stale header cannot grant an ID already recorded in the registry. */
	if (hdr.srh_next_id < SB_REGISTRY_FIRST_ID) {
		free(entries);
		return -EINVAL;
	}
	for (uint32_t i = 0; i < hdr.srh_count; i++) {
		if (entries[i].sre_id < SB_REGISTRY_FIRST_ID ||
		    entries[i].sre_id >= hdr.srh_next_id) {
			free(entries);
			return -EINVAL;
		}
		/* Both fixed-width strings reach string-taking SB constructors. */
		if (!entries[i].sre_path[0] ||
		    !memchr(entries[i].sre_path, '\0',
			    sizeof(entries[i].sre_path)) ||
		    !memchr(entries[i].sre_backend_path, '\0',
			    sizeof(entries[i].sre_backend_path))) {
			free(entries);
			return -EINVAL;
		}
		if (entries[i].sre_nflavors > SB_REGISTRY_MAX_FLAVORS ||
		    entries[i].sre_ndstores > SB_REGISTRY_MAX_DSTORES) {
			free(entries);
			return -EINVAL;
		}
		if (entries[i].sre_state > SB_UNMOUNTED ||
		    entries[i].sre_storage_type > REFFS_STORAGE_ROCKSDB) {
			free(entries);
			return -EINVAL;
		}
		if (!registry_layout_policy_valid(
				entries[i].sre_layout_types,
				entries[i].sre_checksum_algorithm,
				&entries[i].sre_default_coding)) {
			free(entries);
			return -EINVAL;
		}
		struct super_block *existing =
			super_block_find_for_listener(entries[i].sre_id, 0);

		if (existing) {
			bool same = sb_registry_same_native(&entries[i], existing);

			super_block_put(existing);
			if (!same) {
				free(entries);
				return -EEXIST;
			}
		}
		for (uint32_t j = 0; j < i; j++) {
			if (entries[i].sre_id == entries[j].sre_id) {
				free(entries);
				return -EINVAL;
			}
		}
	}
	ret = pthread_mutex_lock(&sb_registry_mutex);
	if (ret) {
		free(entries);
		return -ret;
	}
	if (sb_next_id < hdr.srh_next_id)
		sb_next_id = hdr.srh_next_id;
	ret = pthread_mutex_unlock(&sb_registry_mutex);
	if (ret) {
		free(entries);
		return -ret;
	}

	/* Recreate each superblock. */
	for (uint32_t i = 0; i < hdr.srh_count; i++) {
		struct sb_registry_entry *e = &entries[i];

		/* Skip if this sb already exists (e.g., root). */
		struct super_block *existing =
			super_block_find_for_listener(e->sre_id, 0);

		if (existing) {
			bool same = sb_registry_same_native(e, existing);

			super_block_put(existing);
			if (!same) {
				ret = -EEXIST;
				break;
			}
			continue;
		}

		const char *backend =
			e->sre_backend_path[0] ? e->sre_backend_path : NULL;
		struct super_block *sb = super_block_alloc(
			e->sre_id, e->sre_path,
			(enum reffs_storage_type)e->sre_storage_type, backend);
		if (!sb) {
			LOG("sb_registry_load: failed to alloc sb %lu",
			    (unsigned long)e->sre_id);
			ret = -ENOMEM;
			break;
		}

		/* Restore persisted UUID, layout types, flavors, dstores. */
		uuid_copy(sb->sb_uuid, e->sre_uuid);
		sb->sb_layout_types = e->sre_layout_types;

		if (e->sre_nflavors > 0 &&
		    e->sre_nflavors <= SB_REGISTRY_MAX_FLAVORS) {
			enum reffs_auth_flavor flavors[SB_REGISTRY_MAX_FLAVORS];

			for (uint32_t f = 0; f < e->sre_nflavors; f++)
				flavors[f] = (enum reffs_auth_flavor)
						     e->sre_flavors[f];
			super_block_set_flavors(sb, flavors, e->sre_nflavors);
		}

		if (e->sre_ndstores > 0 &&
		    e->sre_ndstores <= SB_REGISTRY_MAX_DSTORES) {
			sb->sb_ndstores = e->sre_ndstores;
			for (uint32_t d = 0; d < e->sre_ndstores; d++)
				sb->sb_dstore_ids[d] = e->sre_dstore_ids[d];
		}
		sb->sb_stripe_unit = e->sre_stripe_unit;
		sb->sb_checksum_algorithm = e->sre_checksum_algorithm;
		sb->sb_default_coding = e->sre_default_coding;

		ret = super_block_dirent_create(sb, NULL,
						reffs_life_action_birth);
		if (ret) {
			LOG("sb_registry_load: dirent_create failed for sb %lu",
			    (unsigned long)e->sre_id);
			/* Keep the allocation reference until namespace teardown.
			 * The sb is on the global list even when root creation fails;
			 * dropping it here would make that walk release it twice. */
			break;
		}

		/* Restore per-sb client rules (absent file = no rules). */
		{
			int cr = sb_registry_load_client_rules(state_dir,
							       e->sre_id, sb);

			if (cr && cr != -ENOENT) {
				LOG("sb_registry_load: client rules load failed for sb %lu: %d",
				    (unsigned long)e->sre_id, cr);
				ret = cr;
				break;
			}
		}

		/* Restore lifecycle state. */
		if (e->sre_state == SB_MOUNTED) {
			/* Ensure mount path exists (may have been lost
			 * if the data directory was wiped). */
			reffs_fs_mkdir_p(e->sre_path, 0755);
			ret = super_block_mount(sb, e->sre_path);
			if (ret)
				LOG("sb_registry_load: mount failed for sb %lu: %d",
				    (unsigned long)e->sre_id, ret);
			if (ret)
				break;
		}
	}

	free(entries);
	return ret;
}

/* ------------------------------------------------------------------ */
/* Per-sb client rules persistence                                     */
/* ------------------------------------------------------------------ */

static int sb_client_rules_save_values(const char *state_dir, uint64_t sb_id,
			      const struct sb_client_rule *rules,
			      unsigned int nrules)
{
	char path[PATH_MAX];
	char tmp[PATH_MAX];
	int fd = -1, dirfd;
	int ret = 0;

	if (!state_dir || nrules > SB_MAX_CLIENT_RULES || (nrules && !rules))
		return -EINVAL;
	for (unsigned int i = 0; i < nrules; i++) {
		if (rules[i].scr_nflavors > SB_REGISTRY_MAX_FLAVORS)
			return -EINVAL;
	}

	if (snprintf(path, sizeof(path), "%s/sb_%lu.clients", state_dir,
		     (unsigned long)sb_id) >= (int)sizeof(path))
		return -ENAMETOOLONG;
	if (snprintf(tmp, sizeof(tmp), "%s.tmp", path) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;

	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return -errno;

	/* Write rule count. */
	ret = registry_write_full(fd, &nrules, sizeof(nrules));
	if (ret)
		goto err_close;

	/* Write each rule in the on-disk format. */
	for (unsigned int i = 0; i < nrules; i++) {
		const struct sb_client_rule *r = &rules[i];
		struct sb_registry_client_rule rec;

		memset(&rec, 0, sizeof(rec));
		strncpy(rec.srcr_match, r->scr_match,
			SB_REGISTRY_CLIENT_MATCH_MAX - 1);
		if (r->scr_rw)
			rec.srcr_flags |= SRCR_RW;
		if (r->scr_root_squash)
			rec.srcr_flags |= SRCR_ROOT_SQUASH;
		if (r->scr_all_squash)
			rec.srcr_flags |= SRCR_ALL_SQUASH;
		rec.srcr_nflavors = r->scr_nflavors;
		for (unsigned int f = 0;
		     f < r->scr_nflavors && f < SB_REGISTRY_MAX_FLAVORS; f++)
			rec.srcr_flavors[f] = (uint32_t)r->scr_flavors[f];

		ret = registry_write_full(fd, &rec, sizeof(rec));
		if (ret)
			goto err_close;
	}

	if (reffs_fdatasync(fd)) {
		ret = -errno;
		goto err_close;
	}
	if (close(fd)) {
		ret = -errno;
		fd = -1;
		unlink(tmp);
		return ret;
	}
	fd = -1;

	if (rename(tmp, path)) {
		ret = -errno;
		unlink(tmp);
		return ret;
	}
	dirfd = open(state_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dirfd < 0)
		return -errno; /* rename succeeded; durability is uncertain */
	if (sb_registry_sync_directory(dirfd))
		ret = -errno;
	if (close(dirfd) && !ret)
		ret = -errno;
	return ret;

err_close:
	close(fd);
	unlink(tmp);
	return ret;
}

int sb_client_rules_save(const char *state_dir, uint64_t sb_id,
			 const struct super_block *sb)
{
	if (!sb)
		return -EINVAL;
	return sb_client_rules_save_values(state_dir, sb_id,
					   sb->sb_client_rules,
					   sb->sb_nclient_rules);
}

int sb_client_rules_persist_and_apply(const char *state_dir, uint64_t sb_id,
				      struct super_block *sb,
				      const struct sb_client_rule *rules,
				      unsigned int nrules)
{
	int ret;

	if (!sb)
		return -EINVAL;
	ret = sb_client_rules_save_values(state_dir, sb_id, rules, nrules);
	if (ret)
		return ret;
	super_block_set_client_rules(sb, rules, nrules);
	return 0;
}

int sb_client_rules_load(const char *state_dir, uint64_t sb_id,
			 struct super_block *sb)
{
	char path[PATH_MAX];
	int fd;
	ssize_t n;
	uint32_t nrules;

	if (!state_dir)
		return -EINVAL;

	if (snprintf(path, sizeof(path), "%s/sb_%lu.clients", state_dir,
		     (unsigned long)sb_id) >= (int)sizeof(path))
		return -ENAMETOOLONG;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return (errno == ENOENT) ? -ENOENT : -errno;

	n = read(fd, &nrules, sizeof(nrules));
	if (n != (ssize_t)sizeof(nrules)) {
		int ret = (n < 0) ? -errno : -EINVAL;

		close(fd);
		return ret;
	}

	/* Cap to prevent absurd allocations from corrupt files. */
	if (nrules > SB_MAX_CLIENT_RULES) {
		LOG("sb_client_rules_load: sb %lu: rule count %u > max %u",
		    (unsigned long)sb_id, nrules, SB_MAX_CLIENT_RULES);
		close(fd);
		return -EINVAL;
	}

	struct sb_client_rule rules[SB_MAX_CLIENT_RULES];

	memset(rules, 0, sizeof(rules));

	for (uint32_t i = 0; i < nrules; i++) {
		struct sb_registry_client_rule rec;

		n = read(fd, &rec, sizeof(rec));
		if (n != (ssize_t)sizeof(rec)) {
			int ret = (n < 0) ? -errno : -EINVAL;

			close(fd);
			return ret;
		}

		strncpy(rules[i].scr_match, rec.srcr_match,
			SB_CLIENT_MATCH_MAX - 1);
		rules[i].scr_rw = !!(rec.srcr_flags & SRCR_RW);
		rules[i].scr_root_squash =
			!!(rec.srcr_flags & SRCR_ROOT_SQUASH);
		rules[i].scr_all_squash = !!(rec.srcr_flags & SRCR_ALL_SQUASH);

		uint32_t nf = rec.srcr_nflavors;

		if (nf > SB_REGISTRY_MAX_FLAVORS) {
			close(fd);
			return -EINVAL;
		}
		rules[i].scr_nflavors = nf;
		for (uint32_t f = 0; f < nf; f++)
			rules[i].scr_flavors[f] =
				(enum reffs_auth_flavor)rec.srcr_flavors[f];
	}

	char trailing;

	n = read(fd, &trailing, sizeof(trailing));
	if (n != 0) {
		int ret = (n < 0) ? -errno : -EINVAL;

		close(fd);
		return ret;
	}
	if (close(fd))
		return -errno;

	super_block_set_client_rules(sb, rules, nrules);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Orphan detection                                                    */
/* ------------------------------------------------------------------ */

int sb_registry_detect_orphans(const char *state_dir)
{
	char path[PATH_MAX];
	int ret;
	int orphan_count = 0;

	if (!state_dir)
		return -EINVAL;

	/* Load the registry to know what's expected. */
	if (snprintf(path, sizeof(path), "%s/%s", state_dir,
		     SB_REGISTRY_FILE) >= (int)sizeof(path))
		return -ENAMETOOLONG;

	/* Read the registry header + entries. */
	int fd = open(path, O_RDONLY);

	if (fd < 0)
		return (errno == ENOENT) ? 0 : -errno;

	struct sb_registry_header hdr;
	ssize_t n = read(fd, &hdr, sizeof(hdr));

	if (n != (ssize_t)sizeof(hdr) || hdr.srh_magic != SB_REGISTRY_MAGIC) {
		close(fd);
		return -EINVAL;
	}

	uint64_t *known_ids = NULL;
	uint32_t known_count = 0;

	if (hdr.srh_count > 0) {
		struct sb_registry_entry *entries =
			calloc(hdr.srh_count, sizeof(*entries));
		if (!entries) {
			close(fd);
			return -ENOMEM;
		}
		size_t esz = hdr.srh_count * sizeof(*entries);

		n = read(fd, entries, esz);
		close(fd);
		fd = -1;

		if (n != (ssize_t)esz) {
			free(entries);
			return -EINVAL;
		}

		known_ids = calloc(hdr.srh_count, sizeof(*known_ids));
		if (!known_ids) {
			free(entries);
			return -ENOMEM;
		}
		for (uint32_t i = 0; i < hdr.srh_count; i++)
			known_ids[i] = entries[i].sre_id;
		known_count = hdr.srh_count;
		free(entries);
	} else {
		close(fd);
	}

	/* Scan state_dir for sb_<id>/ directories. */
	DIR *dir = opendir(state_dir);

	if (!dir) {
		ret = -errno;
		free(known_ids);
		return ret;
	}

	struct dirent *de;

	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "sb_", 3) != 0)
			continue;

		char *endp;
		unsigned long id = strtoul(de->d_name + 3, &endp, 10);

		if (*endp != '\0')
			continue; /* not sb_<number> */

		/* Check if this id is in the registry. */
		int found = 0;

		for (uint32_t i = 0; i < known_count; i++) {
			if (known_ids[i] == id) {
				found = 1;
				break;
			}
		}

		if (!found) {
			LOG("sb_registry: orphan directory %s/%s "
			    "(not in registry -- may be stale or "
			    "referral source, not deleting)",
			    state_dir, de->d_name);
			orphan_count++;
		}
	}

	closedir(dir);
	free(known_ids);
	return orphan_count;
}

uint64_t sb_registry_alloc_id(const char *state_dir)
{
	uint64_t id;
	uint32_t next_id;
	int ret = pthread_mutex_lock(&sb_registry_mutex);

	if (ret)
		return 0;
	/* The next ID is stored as a 32-bit value in the V1 registry. */
	if (!sb_next_id || sb_next_id == UINT32_MAX) {
		pthread_mutex_unlock(&sb_registry_mutex);
		return 0;
	}
	id = sb_next_id++;
	next_id = sb_next_id;

	/*
	 * Persist the incremented counter immediately. On failure the
	 * in-core counter still advances, so callers won't reuse id, but
	 * a persistent caller must not treat that id as issued.
	 */
	if (state_dir) {
		ret = sb_registry_save_locked(state_dir);
		if (ret) {
			LOG("sb_registry_save(%s) failed: %d -- in-core "
			    "counter advanced to %" PRIu32 " but disk "
			    "registry is stale",
			    state_dir, ret, next_id);
		}
	}
	int unlock_error = pthread_mutex_unlock(&sb_registry_mutex);

	return ret || unlock_error ? 0 : id;
}
