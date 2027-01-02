/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V4_ROCKSDB_BIRTH_COUNTER_H
#define _REFFS_V4_ROCKSDB_BIRTH_COUNTER_H

#include <stddef.h>
#include <stdint.h>

#define REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN 96U
#define REFFS_V4_ROCKSDB_BIRTH_COUNTER_KEY "v4birth-highwater"

/* Offline candidate only. A decoded counter neither proves index
 * completeness nor grants a writer ownership of the namespace. */
struct reffs_v4_rocksdb_birth_counter {
	uint8_t store_id[16];
	uint64_t high_water;
};

int reffs_v4_rocksdb_birth_counter_encode(
	const struct reffs_v4_rocksdb_birth_counter *record,
	uint8_t out[REFFS_V4_ROCKSDB_BIRTH_COUNTER_LEN]);
int reffs_v4_rocksdb_birth_counter_decode(
	const uint8_t *bytes, size_t length,
	struct reffs_v4_rocksdb_birth_counter *record);

#endif
