/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_grant_return_recover.h"
#include "nfs4/v4_ioerr_batch_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"
#include "nfs4/v4_issued_layout_io.h"

#define MAX_RECOVER_RECEIPTS 32U

int reffs_v4_grant_return_recover_at(
	int dirfd, const char *batch_name, const uint8_t store_id[16],
	const uint8_t super_id[16], const uint8_t file_id[16],
	uint64_t inode_no, size_t max_batch_bytes,
	struct reffs_v4_ioerr_batch *batch_out, uint8_t *seals_out,
	size_t seals_capacity, struct reffs_v4_ioerr_receipt *receipts_out,
	size_t receipts_capacity)
{
	struct reffs_v4_ioerr_receipt receipts[MAX_RECOVER_RECEIPTS];
	struct reffs_v4_issued_layout grant;
	struct reffs_v4_ioerr_batch batch;
	uint8_t body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint8_t seals[MAX_RECOVER_RECEIPTS * 32];
	char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
	char grant_name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN];
	int ret;

	if (dirfd < 0 || !batch_name || !store_id || !super_id || !file_id ||
	    !inode_no || !batch_out || !seals_out || !receipts_out)
		return -EINVAL;
	if (max_batch_bytes >
	    REFFS_V4_IOERR_BATCH_FIXED_LEN + MAX_RECOVER_RECEIPTS * 32)
		max_batch_bytes = REFFS_V4_IOERR_BATCH_FIXED_LEN +
				  MAX_RECOVER_RECEIPTS * 32;
	ret = reffs_v4_ioerr_batch_read_at(dirfd, batch_name, store_id,
					   super_id, file_id, inode_no,
					   max_batch_bytes, &batch, seals,
					   MAX_RECOVER_RECEIPTS);
	if (ret)
		return ret;
	if ((size_t)batch.receipt_count > seals_capacity / 32 ||
	    batch.receipt_count > receipts_capacity)
		return -ENOSPC;
	ret = reffs_v4_issued_layout_name_for(batch.file_id, batch.grant_serial,
					      grant_name, sizeof(grant_name));
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_read_at(dirfd, grant_name, batch.store_id,
					     batch.super_id, batch.file_id,
					     batch.inode_no, batch.grant_serial,
					     &grant, body, sizeof(body));
	if (ret)
		return ret;
	for (uint32_t i = 0; i < batch.receipt_count; i++) {
		ret = reffs_v4_ioerr_receipt_name_from_seal(
			seals + (size_t)i * 32, name, sizeof(name));
		if (ret)
			return ret;
		ret = reffs_v4_ioerr_receipt_read_at(dirfd, name, store_id,
						     super_id, file_id,
						     inode_no, &receipts[i]);
		if (ret)
			return ret;
	}
	ret = reffs_v4_grant_receipts_bind(&grant, &batch, receipts,
					   batch.receipt_count,
					   (size_t)batch.receipt_count * 32);
	if (ret)
		return ret;
	memcpy(seals_out, seals, (size_t)batch.receipt_count * 32);
	memcpy(receipts_out, receipts,
	       (size_t)batch.receipt_count * sizeof(*receipts_out));
	batch.receipt_seals = seals_out;
	*batch_out = batch;
	return 0;
}

static int compare_names(const void *a, const void *b)
{
	return strcmp(a, b);
}

static bool final_name(const char *name, const char *prefix, size_t length)
{
	return !strncmp(name, prefix, 6) && strlen(name) == length &&
	       !strcmp(name + length - 4, ".rec");
}

static bool grant_name(const char *name)
{
	if (!final_name(name, "grant-", 59) || name[38] != '-')
		return false;
	for (size_t i = 6; i < 55; i++) {
		if (i == 38)
			continue;
		if (!((name[i] >= '0' && name[i] <= '9') ||
		      (name[i] >= 'a' && name[i] <= 'f')))
			return false;
	}
	return true;
}

static int validate_grant_at(int dirfd, const char *name,
			     const uint8_t store_id[16],
			     const uint8_t super_id[16],
			     const uint8_t file_id[16], uint64_t inode_no)
{
	struct reffs_v4_issued_layout grant;
	uint8_t body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	uint64_t serial = 0;

	for (size_t i = 39; i < 55; i++) {
		unsigned int digit = name[i] <= '9' ? name[i] - '0' :
						      name[i] - 'a' + 10;

		serial = (serial << 4) | digit;
	}
	if (!serial)
		return -EBADMSG;
	return reffs_v4_issued_layout_read_at(dirfd, name, store_id, super_id,
					      file_id, inode_no, serial, &grant,
					      body, sizeof(body));
}

int reffs_v4_grant_return_scan_at(
	int dirfd, const uint8_t store_id[16], const uint8_t super_id[16],
	const uint8_t file_id[16], uint64_t inode_no, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], size_t capacity,
	size_t *count)
{
	char (*batches)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	char (*receipt_names)[REFFS_V4_IOERR_RECEIPT_NAME_LEN] = NULL;
	bool *receipt_seen = NULL;
	struct dirent *entry;
	DIR *directory;
	size_t batch_count = 0, receipt_count = 0, receipt_capacity;
	size_t entries = 0;
	int scanfd, ret = 0;

	if (dirfd < 0 || !store_id || !super_id || !file_id || !inode_no ||
	    !count || (capacity && !names_out) || capacity > SIZE_MAX / 32 ||
	    capacity > SIZE_MAX / sizeof(*batches) ||
	    capacity * 32 > SIZE_MAX / sizeof(*receipt_names))
		return -EINVAL;
	receipt_capacity = capacity * 32;
	if (capacity) {
		batches = calloc(capacity, sizeof(*batches));
		receipt_names =
			calloc(receipt_capacity, sizeof(*receipt_names));
		receipt_seen = calloc(receipt_capacity, sizeof(*receipt_seen));
		if (!batches || !receipt_names || !receipt_seen) {
			ret = -ENOMEM;
			goto out;
		}
	}
	/* A fresh file description leaves the caller's directory offset alone. */
	scanfd = openat(dirfd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (scanfd < 0) {
		ret = -errno;
		goto out;
	}
	directory = fdopendir(scanfd);
	if (!directory) {
		ret = -errno;
		close(scanfd);
		goto out;
	}
	for (;;) {
		errno = 0;
		entry = readdir(directory);
		if (!entry) {
			if (errno)
				ret = -errno;
			break;
		}
		if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
			continue;
		if (entries == max_entries) {
			ret = -E2BIG;
			break;
		}
		entries++;
		if (final_name(entry->d_name, "batch-", 74)) {
			if (batch_count == capacity) {
				ret = -ENOSPC;
				break;
			}
			memcpy(batches[batch_count++], entry->d_name, 75);
		} else if (final_name(entry->d_name, "ioerr-", 74)) {
			if (receipt_count == receipt_capacity) {
				ret = -ENOSPC;
				break;
			}
			memcpy(receipt_names[receipt_count++], entry->d_name,
			       75);
		} else {
			if (!grant_name(entry->d_name)) {
				ret = -EBADMSG;
				break;
			}
			ret = validate_grant_at(dirfd, entry->d_name, store_id,
						super_id, file_id, inode_no);
			if (ret)
				break;
		}
	}
	if (closedir(directory) < 0 && !ret)
		ret = -errno;
	if (ret)
		goto out;
	for (size_t i = 0; i < batch_count; i++) {
		struct reffs_v4_ioerr_receipt receipts[MAX_RECOVER_RECEIPTS];
		struct reffs_v4_ioerr_batch batch;
		uint8_t seals[MAX_RECOVER_RECEIPTS * 32];

		ret = reffs_v4_grant_return_recover_at(
			dirfd, batches[i], store_id, super_id, file_id,
			inode_no, max_batch_bytes, &batch, seals, sizeof(seals),
			receipts, MAX_RECOVER_RECEIPTS);
		if (ret)
			goto out;
		for (uint32_t j = 0; j < batch.receipt_count; j++) {
			char name[REFFS_V4_IOERR_RECEIPT_NAME_LEN];
			bool found = false;

			ret = reffs_v4_ioerr_receipt_name_from_seal(
				seals + (size_t)j * 32, name, sizeof(name));
			if (ret)
				goto out;
			for (size_t k = 0; k < receipt_count; k++) {
				if (!strcmp(name, receipt_names[k])) {
					receipt_seen[k] = true;
					found = true;
					break;
				}
			}
			if (!found) {
				ret = -EBADMSG;
				goto out;
			}
		}
	}
	for (size_t i = 0; i < receipt_count; i++) {
		if (!receipt_seen[i]) {
			ret = -EBADMSG;
			goto out;
		}
	}
	if (batch_count > 1)
		qsort(batches, batch_count, sizeof(*batches), compare_names);
	if (batch_count)
		memcpy(names_out, batches, batch_count * sizeof(*batches));
	*count = batch_count;
out:
	free(receipt_seen);
	free(receipt_names);
	free(batches);
	return ret;
}
