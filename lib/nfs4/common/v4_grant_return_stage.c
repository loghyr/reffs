/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nfs4/v4_grant_return_bind.h"
#include "nfs4/v4_grant_return_stage.h"
#include "nfs4/v4_ioerr_batch_io.h"
#include "nfs4/v4_ioerr_receipt_io.h"
#include "nfs4/v4_issued_layout_io.h"

#define MAX_REPORT_RECEIPTS 32U
#define MAX_REPORT_BODY (8U + MAX_REPORT_RECEIPTS * 60U)

static bool prefix_valid(const char *prefix)
{
	size_t length;

	if (!prefix || !*prefix || !strcmp(prefix, ".") ||
	    !strcmp(prefix, "..") || strchr(prefix, '/'))
		return false;
	length = strnlen(prefix, 100);
	return length && length < 100;
}

int reffs_v4_grant_return_stage_at(int dirfd, const char *temp_prefix,
				   const struct reffs_v4_ioerr_batch *batch,
				   const uint8_t *raw_body, size_t raw_body_len,
				   const struct reffs_v4_ioerr_receipt *receipts,
				   size_t receipt_count, bool *batch_linked)
{
	struct reffs_v4_issued_layout grant;
	uint8_t grant_body[REFFS_V4_ISSUED_LAYOUT_MAX_BODY];
	char name[REFFS_V4_ISSUED_LAYOUT_NAME_LEN], temp[128];
	int ret, length;
	bool linked;

	if (batch_linked)
		*batch_linked = false;
	if (dirfd < 0 || !prefix_valid(temp_prefix) || !batch || !raw_body ||
	    !raw_body_len || raw_body_len > MAX_REPORT_BODY || !receipts ||
	    !receipt_count || receipt_count > MAX_REPORT_RECEIPTS ||
	    receipt_count != batch->receipt_count || !batch_linked)
		return -EINVAL;
	ret = reffs_v4_issued_layout_name_for(
		batch->file_id, batch->grant_serial, name, sizeof(name));
	if (ret)
		return ret;
	ret = reffs_v4_issued_layout_read_at(dirfd, name, batch->store_id,
					     batch->super_id, batch->file_id,
					     batch->inode_no,
					     batch->grant_serial, &grant,
					     grant_body, sizeof(grant_body));
	if (ret)
		return ret;
	ret = reffs_v4_grant_return_bind(&grant, batch, raw_body, raw_body_len,
					 receipts, receipt_count,
					 receipt_count * 32);
	if (ret)
		return ret;

	for (size_t i = 0; i < receipt_count; i++) {
		length = snprintf(temp, sizeof(temp), "%s-receipt-%02zu",
				  temp_prefix, i);
		if (length < 0 || (size_t)length >= sizeof(temp))
			return -ENAMETOOLONG;
		ret = reffs_v4_ioerr_receipt_publish_at(dirfd, temp,
							&receipts[i], &linked);
		if (ret)
			return ret;
	}
	length = snprintf(temp, sizeof(temp), "%s-batch", temp_prefix);
	if (length < 0 || (size_t)length >= sizeof(temp))
		return -ENAMETOOLONG;
	return reffs_v4_ioerr_batch_publish_at(dirfd, temp, batch,
					       REFFS_V4_IOERR_BATCH_FIXED_LEN +
						       MAX_REPORT_RECEIPTS * 32,
					       batch_linked);
}
