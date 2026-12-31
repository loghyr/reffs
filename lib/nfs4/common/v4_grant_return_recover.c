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
#include "nfs4/v4_return_outcome.h"
#include "nfs4/v4_return_scope.h"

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

static bool outcome_name(const char *name)
{
	if (strncmp(name, "accept-", 7) || strlen(name) != 75 ||
	    strcmp(name + 71, ".rec"))
		return false;
	for (size_t i = 7; i < 71; i++)
		if (!((name[i] >= '0' && name[i] <= '9') ||
		      (name[i] >= 'a' && name[i] <= 'f')))
			return false;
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
	int ret;

	for (size_t i = 39; i < 55; i++) {
		unsigned int digit = name[i] <= '9' ? name[i] - '0' :
						      name[i] - 'a' + 10;

		serial = (serial << 4) | digit;
	}
	if (!serial)
		return -EBADMSG;
	ret = reffs_v4_issued_layout_read_at(dirfd, name, store_id, super_id,
					      file_id, inode_no, serial, &grant,
					      body, sizeof(body));
	return ret ? ret : reffs_v4_issued_layout_body_supported(&grant);
}

static int
grant_return_scan_at(int dirfd, const uint8_t store_id[16],
		     const uint8_t super_id[16], const uint8_t file_id[16],
		     uint64_t inode_no, size_t max_entries,
		     size_t max_batch_bytes,
		     char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN],
		     size_t capacity, bool *accepted_out, size_t *count)
{
	char (*batches)[REFFS_V4_IOERR_BATCH_NAME_LEN] = NULL;
	char (*receipt_names)[REFFS_V4_IOERR_RECEIPT_NAME_LEN] = NULL;
	char (*outcome_names)[REFFS_V4_RETURN_OUTCOME_NAME_LEN] = NULL;
	bool *receipt_seen = NULL;
	bool *accepted = NULL;
	struct dirent *entry;
	DIR *directory;
	size_t batch_count = 0, receipt_count = 0, outcome_count = 0;
	size_t receipt_capacity;
	size_t entries = 0;
	int scanfd, ret = 0;

	if (dirfd < 0 || !store_id || !super_id || !file_id || !inode_no ||
	    !count || (capacity && !names_out) || capacity > SIZE_MAX / 32 ||
	    capacity > SIZE_MAX / sizeof(*batches) ||
	    capacity > SIZE_MAX / sizeof(*outcome_names) ||
	    capacity * 32 > SIZE_MAX / sizeof(*receipt_names))
		return -EINVAL;
	receipt_capacity = capacity * 32;
	if (capacity) {
		batches = calloc(capacity, sizeof(*batches));
		receipt_names =
			calloc(receipt_capacity, sizeof(*receipt_names));
		outcome_names = calloc(capacity, sizeof(*outcome_names));
		receipt_seen = calloc(receipt_capacity, sizeof(*receipt_seen));
		if (accepted_out)
			accepted = calloc(capacity, sizeof(*accepted));
		if (!batches || !receipt_names || !outcome_names ||
		    !receipt_seen || (accepted_out && !accepted)) {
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
		if (!strcmp(entry->d_name, REFFS_V4_RETURN_SCOPE_NAME)) {
			struct reffs_v4_return_scope scope;

			ret = reffs_v4_return_scope_read_at(dirfd, store_id,
							    super_id, NULL,
							    file_id, inode_no,
							    &scope);
			if (ret)
				break;
		} else if (final_name(entry->d_name, "batch-", 74)) {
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
		} else if (outcome_name(entry->d_name)) {
			if (outcome_count == capacity) {
				ret = -ENOSPC;
				break;
			}
			memcpy(outcome_names[outcome_count++], entry->d_name,
			       REFFS_V4_RETURN_OUTCOME_NAME_LEN);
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
	for (size_t i = 0; i < outcome_count; i++) {
		struct reffs_v4_ioerr_receipt receipts[MAX_RECOVER_RECEIPTS];
		struct reffs_v4_ioerr_batch batch;
		uint8_t seals[MAX_RECOVER_RECEIPTS * 32];
		char expected_batch[REFFS_V4_IOERR_BATCH_NAME_LEN];
		bool found = false;

		memcpy(expected_batch, "batch-", 6);
		memcpy(expected_batch + 6, outcome_names[i] + 7, 64);
		memcpy(expected_batch + 70, ".rec", 5);
		for (size_t j = 0; j < batch_count; j++) {
			if (!strcmp(expected_batch, batches[j])) {
				found = true;
				break;
			}
		}
		if (!found) {
			ret = -EBADMSG;
			goto out;
		}
		ret = reffs_v4_return_outcome_read_at(
			dirfd, outcome_names[i], store_id, super_id, file_id,
			inode_no, max_batch_bytes, &batch, seals, sizeof(seals),
			receipts, MAX_RECOVER_RECEIPTS);
		if (ret)
			goto out;
	}
	if (batch_count > 1)
		qsort(batches, batch_count, sizeof(*batches), compare_names);
	for (size_t i = 0; accepted_out && i < batch_count; i++) {
		char expected[REFFS_V4_RETURN_OUTCOME_NAME_LEN];

		ret = reffs_v4_return_outcome_name(batches[i], expected);
		if (ret)
			goto out;
		for (size_t j = 0; j < outcome_count; j++)
			if (!strcmp(expected, outcome_names[j]))
				accepted[i] = true;
	}
	if (batch_count)
		memcpy(names_out, batches, batch_count * sizeof(*batches));
	if (accepted_out && batch_count)
		memcpy(accepted_out, accepted,
		       batch_count * sizeof(*accepted_out));
	*count = batch_count;
out:
	free(accepted);
	free(receipt_seen);
	free(receipt_names);
	free(outcome_names);
	free(batches);
	return ret;
}

int reffs_v4_grant_return_scan_at(
	int dirfd, const uint8_t store_id[16], const uint8_t super_id[16],
	const uint8_t file_id[16], uint64_t inode_no, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], size_t capacity,
	size_t *count)
{
	return grant_return_scan_at(dirfd, store_id, super_id, file_id,
				    inode_no, max_entries, max_batch_bytes,
				    names_out, capacity, NULL, count);
}

int reffs_v4_grant_return_scan_with_outcomes_at(
	int dirfd, const uint8_t store_id[16], const uint8_t super_id[16],
	const uint8_t file_id[16], uint64_t inode_no, size_t max_entries,
	size_t max_batch_bytes,
	char (*names_out)[REFFS_V4_IOERR_BATCH_NAME_LEN], bool *accepted_out,
	size_t capacity, size_t *count)
{
	if (capacity && !accepted_out)
		return -EINVAL;
	return grant_return_scan_at(dirfd, store_id, super_id, file_id,
				    inode_no, max_entries, max_batch_bytes,
				    names_out, capacity, accepted_out, count);
}
