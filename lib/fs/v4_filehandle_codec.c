/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include "reffs/v4_filehandle_codec.h"

static bool id_nonzero(const uint8_t id[16])
{
	uint8_t any = 0;

	for (unsigned int i = 0; i < 16; i++)
		any |= id[i];
	return any != 0;
}

static bool record_valid(const struct reffs_v4_filehandle *record)
{
	return id_nonzero(record->filesystem_id) &&
	       id_nonzero(record->file_id) && record->sb_id && record->inode_no;
}

static void put_u64(uint8_t *dst, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		dst[i] = (uint8_t)(value >> (56 - i * 8));
}

static uint64_t get_u64(const uint8_t *src)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = value << 8 | src[i];
	return value;
}

int reffs_v4_filehandle_encode(const struct reffs_v4_filehandle *record,
			       uint8_t out[REFFS_V4_FILEHANDLE_LEN])
{
	uint8_t bytes[REFFS_V4_FILEHANDLE_LEN] = { 0 };

	if (!record || !out || !record_valid(record))
		return -EINVAL;
	memcpy(bytes, "R4FH", 4);
	bytes[5] = 2; /* independent of the production V1 packed struct */
	bytes[7] = REFFS_V4_FILEHANDLE_LEN;
	memcpy(bytes + 8, record->filesystem_id, 16);
	memcpy(bytes + 24, record->file_id, 16);
	put_u64(bytes + 40, record->sb_id);
	put_u64(bytes + 48, record->inode_no);
	memcpy(out, bytes, sizeof(bytes));
	return 0;
}

int reffs_v4_filehandle_decode(const uint8_t *bytes, size_t length,
			       struct reffs_v4_filehandle *record)
{
	struct reffs_v4_filehandle staged = { 0 };
	uint8_t reserved = 0;

	if (!bytes || !record || length != REFFS_V4_FILEHANDLE_LEN)
		return -EINVAL;
	if (memcmp(bytes, "R4FH", 4) || bytes[4] || bytes[5] != 2 || bytes[6] ||
	    bytes[7] != REFFS_V4_FILEHANDLE_LEN)
		return -EBADMSG;
	for (unsigned int i = 56; i < REFFS_V4_FILEHANDLE_LEN; i++)
		reserved |= bytes[i];
	if (reserved)
		return -EBADMSG;
	memcpy(staged.filesystem_id, bytes + 8, 16);
	memcpy(staged.file_id, bytes + 24, 16);
	staged.sb_id = get_u64(bytes + 40);
	staged.inode_no = get_u64(bytes + 48);
	if (!record_valid(&staged))
		return -EBADMSG;
	*record = staged;
	return 0;
}
