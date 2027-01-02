/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_INODE_CODEC_H
#define _REFFS_V4_INODE_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* Experimental regular-file record. No backend selects these bytes yet. */
#define REFFS_V4_INODE_PREPARING 1U
#define REFFS_V4_INODE_ENABLED 2U
#define REFFS_V4_INODE_MAX_LABEL 256U
#define REFFS_V4_INODE_MIN_LEN 240U
#define REFFS_V4_INODE_MAX_LEN \
	(REFFS_V4_INODE_MIN_LEN + REFFS_V4_INODE_MAX_LABEL)

struct reffs_v4_inode_time {
	int64_t seconds;
	uint32_t nanoseconds;
};

struct reffs_v4_inode_metadata {
	uint64_t uid;
	uint64_t gid;
	uint32_t nlink;
	uint32_t mode;
	int64_t size;
	struct reffs_v4_inode_time times[4]; /* atime, btime, ctime, mtime */
	uint64_t changeid;
	uint64_t attr_flags;
	uint64_t parent_ino;
	uint32_t dev_major;
	uint32_t dev_minor;
	uint32_t sec_label_lfs;
	uint32_t sec_label_pi;
	uint16_t sec_label_len;
	uint8_t sec_label[REFFS_V4_INODE_MAX_LABEL];
};

struct reffs_v4_inode_record {
	uint8_t store_id[16];
	uint8_t super_id[16];
	uint8_t file_id[16]; /* new birth UUID on every new file */
	uint64_t inode_no;
	uint64_t revision;
	uint16_t phase;
	struct reffs_v4_inode_metadata metadata;
};

/* Encode to a caller-owned buffer. On error, leave *written and out alone. */
int reffs_v4_inode_encode(const struct reffs_v4_inode_record *record,
			  uint8_t *out, size_t capacity, size_t *written);

/* Decode exactly one record. On error, leave *record alone. */
int reffs_v4_inode_decode(const uint8_t *bytes, size_t length,
			  struct reffs_v4_inode_record *record);

#endif
