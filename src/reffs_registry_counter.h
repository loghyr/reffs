/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef REFFS_REGISTRY_COUNTER_H
#define REFFS_REGISTRY_COUNTER_H

#include <stdbool.h>
#include <stdint.h>

enum reffs_counter_state {
	REFFS_COUNTER_ABSENT,
	REFFS_COUNTER_VALID,
	REFFS_COUNTER_MALFORMED,
	REFFS_COUNTER_UNREADABLE,
};

struct reffs_counter_view {
	enum reffs_counter_state v1_state;
	enum reffs_counter_state rocksdb_state;
	uint32_t v1_count;
	uint32_t v1_next_id;
	uint64_t v1_max_recorded_id;
	uint32_t rocksdb_next_id;
	bool v1_behind_entries;
	bool rocksdb_behind_entries;
	bool counters_diverge;
	int v1_error;
	int rocksdb_error;
};

/* Offline, read-only observation. V1 records have no listener tag, so the
 * maximum is a recorded ID, not proof of a native-only history. The caller
 * must use a quiescent state directory for a stable migration assessment. */
int reffs_registry_counter_classify(const char *state_dir,
				    struct reffs_counter_view *out);

#endif
