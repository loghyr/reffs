/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/crypto.h>
#include <openssl/sha.h>

#include "reffs/v2_registry_io.h"

#define REGISTRY_NAME "superblocks.registry"
#define V1_MAX_LEN                           \
	(sizeof(struct sb_registry_header) + \
	 REFFS_V2_REGISTRY_MAX_ENTRIES * sizeof(struct sb_registry_entry))
#define V2_MAX_LEN                                                           \
	(REFFS_V2_REGISTRY_HEADER_LEN +                                      \
	 REFFS_V2_REGISTRY_MAX_ENTRIES *                                     \
		 (REFFS_V2_REGISTRY_ENTRY_LEN + REFFS_V2_REGISTRY_REF_LEN) + \
	 REFFS_V2_REGISTRY_SEAL_LEN)

__attribute__((weak)) int reffs_v2_registry_marker_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v2_registry_marker_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

__attribute__((weak)) int
reffs_v2_registry_marker_replace(int dirfd, const char *temp_name)
{
	return renameat(dirfd, temp_name, dirfd, REGISTRY_NAME);
}

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, 256) < 256 && !strchr(name, '/') &&
	       strcmp(name, REGISTRY_NAME);
}

static int read_regular_at(int dirfd, const char *name, size_t maximum,
			   uint8_t **result, size_t *length)
{
	struct stat before, after;
	uint8_t *bytes = NULL, extra;
	size_t size, done = 0;
	ssize_t n;
	int fd, ret = 0;

	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) || before.st_size <= 0 ||
	    (uint64_t)before.st_size > maximum) {
		ret = -EBADMSG;
		goto out;
	}
	size = (size_t)before.st_size;
	bytes = malloc(size);
	if (!bytes) {
		ret = -ENOMEM;
		goto out;
	}
	while (done < size) {
		n = read(fd, bytes + done, size - done);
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
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n) {
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size)
		ret = -EBADMSG;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret) {
		free(bytes);
		return ret;
	}
	*result = bytes;
	*length = size;
	return 0;
}

static bool same_native_entry(const struct sb_registry_entry *a,
			      const struct sb_registry_entry *b)
{
	return a->sre_id == b->sre_id && a->sre_state == b->sre_state &&
	       a->sre_storage_type == b->sre_storage_type &&
	       !memcmp(a->sre_uuid, b->sre_uuid, sizeof(a->sre_uuid)) &&
	       a->sre_layout_types == b->sre_layout_types &&
	       a->sre_nflavors == b->sre_nflavors &&
	       !memcmp(a->sre_flavors, b->sre_flavors,
		       sizeof(a->sre_flavors)) &&
	       a->sre_ndstores == b->sre_ndstores &&
	       !memcmp(a->sre_dstore_ids, b->sre_dstore_ids,
		       sizeof(a->sre_dstore_ids)) &&
	       a->sre_stripe_unit == b->sre_stripe_unit &&
	       a->sre_checksum_algorithm == b->sre_checksum_algorithm &&
	       a->sre_default_coding.cs_encoding_type ==
		       b->sre_default_coding.cs_encoding_type &&
	       a->sre_default_coding.cs_k == b->sre_default_coding.cs_k &&
	       a->sre_default_coding.cs_m == b->sre_default_coding.cs_m &&
	       !memcmp(a->sre_path, b->sre_path, sizeof(a->sre_path)) &&
	       !memcmp(a->sre_backend_path, b->sre_backend_path,
		       sizeof(a->sre_backend_path));
}

static int check_current_v1(int dirfd, const uint8_t expected_digest[32],
			    const uint8_t *candidate, size_t candidate_len)
{
	struct sb_registry_header header;
	struct sb_registry_entry *entries = NULL;
	struct reffs_v2_registry_policy_ref *refs = NULL;
	uint8_t digest[SHA256_DIGEST_LENGTH];
	uint8_t *bytes = NULL;
	uint32_t count, next_id;
	size_t length;
	int ret;

	ret = read_regular_at(dirfd, REGISTRY_NAME, V1_MAX_LEN, &bytes,
			      &length);
	if (ret)
		return ret;
	if (length < sizeof(header)) {
		ret = -EBADMSG;
		goto out;
	}
	memcpy(&header, bytes, sizeof(header));
	if (header.srh_magic != SB_REGISTRY_MAGIC ||
	    header.srh_version != SB_REGISTRY_VERSION ||
	    header.srh_count > REFFS_V2_REGISTRY_MAX_ENTRIES ||
	    header.srh_next_id < SB_REGISTRY_FIRST_ID ||
	    length !=
		    sizeof(header) + (size_t)header.srh_count *
					     sizeof(struct sb_registry_entry)) {
		ret = -EBADMSG;
		goto out;
	}
	if (!SHA256(bytes, length, digest)) {
		ret = -EIO;
		goto out;
	}
	if (CRYPTO_memcmp(digest, expected_digest, sizeof(digest))) {
		ret = -EBADMSG;
		goto out;
	}
	if (header.srh_count) {
		entries = calloc(header.srh_count, sizeof(*entries));
		refs = calloc(header.srh_count, sizeof(*refs));
		if (!entries || !refs) {
			ret = -ENOMEM;
			goto out;
		}
	}
	ret = reffs_v2_registry_decode(candidate, candidate_len, entries, refs,
				       header.srh_count, &count, &next_id);
	if (ret)
		goto out;
	if (count != header.srh_count || next_id != header.srh_next_id) {
		ret = -EBADMSG;
		goto out;
	}
	for (uint32_t i = 0; i < count; i++) {
		struct sb_registry_entry old;

		memcpy(&old, bytes + sizeof(header) + (size_t)i * sizeof(old),
		       sizeof(old));
		if (!same_native_entry(&old, &entries[i])) {
			ret = -EBADMSG;
			goto out;
		}
	}
out:
	free(refs);
	free(entries);
	free(bytes);
	return ret;
}

static int check_candidate_join(int dirfd, const uint8_t *bytes, size_t length)
{
	struct sb_registry_entry *entries = NULL;
	struct reffs_v2_registry_policy_ref *refs = NULL;
	uint32_t count, actual, next_id;
	int ret;

	if (length <
		    REFFS_V2_REGISTRY_HEADER_LEN + REFFS_V2_REGISTRY_SEAL_LEN ||
	    length > V2_MAX_LEN)
		return -EINVAL;
	count = ((uint32_t)bytes[8] << 24) | ((uint32_t)bytes[9] << 16) |
		((uint32_t)bytes[10] << 8) | bytes[11];
	if (count > REFFS_V2_REGISTRY_MAX_ENTRIES)
		return -EBADMSG;
	if (count) {
		entries = calloc(count, sizeof(*entries));
		refs = calloc(count, sizeof(*refs));
		if (!entries || !refs) {
			ret = -ENOMEM;
			goto out;
		}
	}
	ret = reffs_v2_registry_join_policies_at(
		dirfd, bytes, length, entries, refs, count, &actual, &next_id);
out:
	free(refs);
	free(entries);
	return ret;
}

static int write_temp(int dirfd, const char *name, const uint8_t *bytes,
		      size_t length)
{
	size_t done = 0;
	int fd, ret = 0;

	fd = openat(dirfd, name,
		    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -errno;
	while (done < length) {
		ssize_t n = write(fd, bytes + done, length - done);

		if (n > 0) {
			done += n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		break;
	}
	if (!ret && reffs_v2_registry_marker_sync_file(fd) < 0)
		ret = -errno;
	if (close(fd) < 0 && !ret)
		ret = -errno;
	return ret; /* Retain uncertain temporary bytes on failure. */
}

int reffs_v2_registry_publish_fixture_at(int dirfd, const char *temp_name,
					 const uint8_t expected_v1_digest[32],
					 const uint8_t *candidate,
					 size_t length, bool *replaced)
{
	uint8_t *readback = NULL;
	size_t readback_len;
	int ret;

	if (replaced)
		*replaced = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !expected_v1_digest ||
	    !candidate || !replaced)
		return -EINVAL;
	ret = check_candidate_join(dirfd, candidate, length);
	if (ret)
		return ret;
	ret = check_current_v1(dirfd, expected_v1_digest, candidate, length);
	if (ret)
		return ret;
	ret = write_temp(dirfd, temp_name, candidate, length);
	if (ret)
		return ret;
	ret = read_regular_at(dirfd, temp_name, V2_MAX_LEN, &readback,
			      &readback_len);
	if (ret)
		return ret;
	if (readback_len != length || memcmp(readback, candidate, length))
		ret = -EBADMSG;
	free(readback);
	readback = NULL;
	if (ret)
		return ret; /* Retain the uncertain staged file and V1 marker. */
	ret = check_current_v1(dirfd, expected_v1_digest, candidate, length);
	if (ret)
		return ret;
	if (reffs_v2_registry_marker_replace(dirfd, temp_name) < 0)
		return -errno;
	*replaced = true;
	if (reffs_v2_registry_marker_sync_directory(dirfd) < 0)
		return -errno;
	ret = read_regular_at(dirfd, REGISTRY_NAME, V2_MAX_LEN, &readback,
			      &readback_len);
	if (ret)
		return ret;
	if (readback_len != length || memcmp(readback, candidate, length))
		ret = -EBADMSG;
	else
		ret = check_candidate_join(dirfd, readback, readback_len);
	free(readback);
	return ret;
}
