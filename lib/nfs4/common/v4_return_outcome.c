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
#include <openssl/evp.h>

#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_return_outcome.h"

#define MAX_RECEIPTS 32U
#define MAX_BATCH_BYTES (REFFS_V4_IOERR_BATCH_FIXED_LEN + MAX_RECEIPTS * 32U)

static const uint8_t magic[8] = { 'R', 'F', 'A', 'C', 'C', 'V', '0', '4' };
static const uint8_t domain[] = "REFFS-V4-RETURN-ACCEPTANCE";

__attribute__((weak)) int reffs_v4_return_outcome_sync_file(int fd)
{
	return fsync(fd);
}

__attribute__((weak)) int reffs_v4_return_outcome_sync_directory(int dirfd)
{
	return fsync(dirfd);
}

static bool hex_digit(char value)
{
	return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
}

static bool batch_name_valid(const char *name)
{
	if (!name ||
	    strnlen(name, REFFS_V4_IOERR_BATCH_NAME_LEN) !=
		    REFFS_V4_IOERR_BATCH_NAME_LEN - 1 ||
	    memcmp(name, "batch-", 6) || memcmp(name + 70, ".rec", 4))
		return false;
	for (size_t i = 6; i < 70; i++)
		if (!hex_digit(name[i]))
			return false;
	return true;
}

static bool basename_valid(const char *name)
{
	return name && *name && strcmp(name, ".") && strcmp(name, "..") &&
	       strnlen(name, 256) < 256 && !strchr(name, '/');
}

static int seal(const uint8_t *bytes, uint8_t out[32])
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int written = 0;
	int ret = -EIO;

	if (!ctx)
		return -ENOMEM;
	if (EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1 &&
	    EVP_DigestUpdate(ctx, domain, sizeof(domain)) == 1 &&
	    EVP_DigestUpdate(ctx, bytes, REFFS_V4_RETURN_OUTCOME_LEN - 32) ==
		    1 &&
	    EVP_DigestFinal_ex(ctx, out, &written) == 1 && written == 32)
		ret = 0;
	EVP_MD_CTX_free(ctx);
	return ret;
}

int reffs_v4_return_outcome_name(
	const char batch_name[REFFS_V4_IOERR_BATCH_NAME_LEN],
	char name[REFFS_V4_RETURN_OUTCOME_NAME_LEN])
{
	char staged[REFFS_V4_RETURN_OUTCOME_NAME_LEN];

	if (!batch_name_valid(batch_name) || !name)
		return -EINVAL;
	memcpy(staged, "accept-", 7);
	memcpy(staged + 7, batch_name + 6, 64);
	memcpy(staged + 71, ".rec", 4);
	staged[75] = '\0';
	memcpy(name, staged, sizeof(staged));
	return 0;
}

int reffs_v4_return_outcome_encode(const struct reffs_v4_return_outcome *outcome,
				   uint8_t bytes[REFFS_V4_RETURN_OUTCOME_LEN])
{
	uint8_t staged[REFFS_V4_RETURN_OUTCOME_LEN] = { 0 };
	int ret;

	if (!outcome || !bytes || !batch_name_valid(outcome->batch_name))
		return -EINVAL;
	memcpy(staged, magic, sizeof(magic));
	staged[11] = 1;
	staged[14] = REFFS_V4_RETURN_OUTCOME_LEN >> 8;
	staged[15] = REFFS_V4_RETURN_OUTCOME_LEN;
	memcpy(staged + 16, outcome->batch_name, 74);
	memcpy(staged + 92, outcome->batch_seal, 32);
	ret = seal(staged, staged + 124);
	if (!ret)
		memcpy(bytes, staged, sizeof(staged));
	return ret;
}

int reffs_v4_return_outcome_decode(const uint8_t *bytes, size_t length,
				   struct reffs_v4_return_outcome *outcome)
{
	struct reffs_v4_return_outcome staged = { 0 };
	uint8_t expected[32];
	int ret;

	if (!bytes || !outcome || length != REFFS_V4_RETURN_OUTCOME_LEN ||
	    memcmp(bytes, magic, sizeof(magic)) || bytes[8] || bytes[9] ||
	    bytes[10] || bytes[11] != 1 || bytes[12] || bytes[13] ||
	    bytes[14] != REFFS_V4_RETURN_OUTCOME_LEN >> 8 ||
	    bytes[15] != (uint8_t)REFFS_V4_RETURN_OUTCOME_LEN || bytes[90] ||
	    bytes[91])
		return -EINVAL;
	ret = seal(bytes, expected);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(expected, bytes + 124, 32))
		return -EBADMSG;
	memcpy(staged.batch_name, bytes + 16, 74);
	if (!batch_name_valid(staged.batch_name))
		return -EBADMSG;
	memcpy(staged.batch_seal, bytes + 92, 32);
	*outcome = staged;
	return 0;
}

static int read_record_at(int dirfd, const char *name,
			  uint8_t bytes[REFFS_V4_RETURN_OUTCOME_LEN], bool sync)
{
	struct stat before, after;
	uint8_t extra;
	size_t done = 0;
	ssize_t n;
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
	    before.st_size != REFFS_V4_RETURN_OUTCOME_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	while (done < REFFS_V4_RETURN_OUTCOME_LEN) {
		n = read(fd, bytes + done, REFFS_V4_RETURN_OUTCOME_LEN - done);
		if (n > 0) {
			done += (size_t)n;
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
	if (fstat(fd, &after)) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size) {
		ret = -EBADMSG;
		goto out;
	}
	if (sync && reffs_v4_return_outcome_sync_file(fd))
		ret = -errno;
out:
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

static int joined_outcome(int dirfd, const char *batch_name,
			  const uint8_t store_id[16],
			  const uint8_t super_id[16], const uint8_t file_id[16],
			  uint64_t inode_no, size_t max_batch_bytes,
			  struct reffs_v4_return_outcome *outcome,
			  struct reffs_v4_ioerr_batch *batch,
			  uint8_t seals[MAX_RECEIPTS * 32],
			  struct reffs_v4_ioerr_receipt receipts[MAX_RECEIPTS])
{
	uint8_t encoded[MAX_BATCH_BYTES];
	size_t written;
	int ret;

	if (!batch_name_valid(batch_name))
		return -EINVAL;
	ret = reffs_v4_grant_return_recover_at(dirfd, batch_name, store_id,
					       super_id, file_id, inode_no,
					       max_batch_bytes, batch, seals,
					       MAX_RECEIPTS * 32, receipts,
					       MAX_RECEIPTS);
	if (ret)
		return ret;
	ret = reffs_v4_ioerr_batch_encode(batch, encoded, sizeof(encoded),
					  &written);
	if (ret)
		return ret;
	if (written < 32)
		return -EBADMSG;
	memcpy(outcome->batch_name, batch_name, REFFS_V4_IOERR_BATCH_NAME_LEN);
	memcpy(outcome->batch_seal, encoded + written - 32, 32);
	return 0;
}

int reffs_v4_return_outcome_publish_at(int dirfd, const char *temp_name,
				       const char *batch_name,
				       const uint8_t store_id[16],
				       const uint8_t super_id[16],
				       const uint8_t file_id[16],
				       uint64_t inode_no,
				       size_t max_batch_bytes, bool *linked)
{
	struct reffs_v4_ioerr_receipt receipts[MAX_RECEIPTS];
	struct reffs_v4_ioerr_batch batch;
	struct reffs_v4_return_outcome outcome;
	uint8_t seals[MAX_RECEIPTS * 32];
	uint8_t bytes[REFFS_V4_RETURN_OUTCOME_LEN], existing[sizeof(bytes)];
	char name[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	struct stat found;
	size_t done = 0;
	int fd, ret;

	if (linked)
		*linked = false;
	if (dirfd < 0 || !basename_valid(temp_name) || !batch_name ||
	    !store_id || !super_id || !file_id || !inode_no || !linked)
		return -EINVAL;
	ret = joined_outcome(dirfd, batch_name, store_id, super_id, file_id,
			     inode_no, max_batch_bytes, &outcome, &batch, seals,
			     receipts);
	if (ret)
		return ret;
	ret = reffs_v4_return_outcome_name(batch_name, name);
	if (ret)
		return ret;
	if (!strcmp(temp_name, name))
		return -EINVAL;
	ret = reffs_v4_return_outcome_encode(&outcome, bytes);
	if (ret)
		return ret;
	if (!fstatat(dirfd, name, &found, AT_SYMLINK_NOFOLLOW)) {
		ret = read_record_at(dirfd, name, existing, true);
		if (ret)
			return ret;
		if (memcmp(existing, bytes, sizeof(bytes)))
			return -EBADMSG;
		return reffs_v4_return_outcome_sync_directory(dirfd) ? -errno :
								       0;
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
			done += (size_t)n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EIO;
		goto close_temp;
	}
	ret = reffs_v4_return_outcome_sync_file(fd) ? -errno : 0;
close_temp:
	if (close(fd) && !ret)
		ret = -errno;
	if (ret)
		return ret;
	if (linkat(dirfd, temp_name, dirfd, name, 0))
		return -errno;
	*linked = true;
	if (unlinkat(dirfd, temp_name, 0))
		return -errno;
	return reffs_v4_return_outcome_sync_directory(dirfd) ? -errno : 0;
}

int reffs_v4_return_outcome_read_at(int dirfd, const char *outcome_name,
				    const uint8_t store_id[16],
				    const uint8_t super_id[16],
				    const uint8_t file_id[16],
				    uint64_t inode_no, size_t max_batch_bytes,
				    struct reffs_v4_ioerr_batch *batch_out,
				    uint8_t *seals_out, size_t seals_capacity,
				    struct reffs_v4_ioerr_receipt *receipts_out,
				    size_t receipts_capacity)
{
	struct reffs_v4_ioerr_receipt receipts[MAX_RECEIPTS];
	struct reffs_v4_ioerr_batch batch;
	struct reffs_v4_return_outcome saved, joined;
	uint8_t seals[MAX_RECEIPTS * 32];
	uint8_t bytes[REFFS_V4_RETURN_OUTCOME_LEN];
	char expected[REFFS_V4_RETURN_OUTCOME_NAME_LEN];
	int ret;

	if (dirfd < 0 || !basename_valid(outcome_name) || !store_id ||
	    !super_id || !file_id || !inode_no || !batch_out || !seals_out ||
	    !receipts_out)
		return -EINVAL;
	ret = read_record_at(dirfd, outcome_name, bytes, false);
	if (ret)
		return ret;
	ret = reffs_v4_return_outcome_decode(bytes, sizeof(bytes), &saved);
	if (ret)
		return ret;
	ret = reffs_v4_return_outcome_name(saved.batch_name, expected);
	if (ret || strcmp(expected, outcome_name))
		return -EBADMSG;
	ret = joined_outcome(dirfd, saved.batch_name, store_id, super_id,
			     file_id, inode_no, max_batch_bytes, &joined,
			     &batch, seals, receipts);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(saved.batch_seal, joined.batch_seal, 32))
		return -EBADMSG;
	if (seals_capacity < (size_t)batch.receipt_count * 32 ||
	    receipts_capacity < batch.receipt_count)
		return -ENOSPC;
	memcpy(seals_out, seals, (size_t)batch.receipt_count * 32);
	memcpy(receipts_out, receipts,
	       (size_t)batch.receipt_count * sizeof(*receipts_out));
	batch.receipt_seals = seals_out;
	*batch_out = batch;
	return 0;
}
