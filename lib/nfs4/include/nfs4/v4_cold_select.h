/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_V4_COLD_SELECT_H
#define _REFFS_NFS4_V4_COLD_SELECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "reffs/v4_manifest_codec.h"
#include "reffs/v4_inode_codec.h"

#define REFFS_V4_COLD_MAX_OBJECTS (2U * REFFS_V4_MANIFEST_MAX_ENTRIES * 3U)

struct reffs_v4_cold_slot {
	const uint8_t *bytes; /* NULL with length zero means absent */
	size_t length;
};

struct reffs_v4_cold_object {
	uint64_t index;
	uint64_t generation_id;
	const uint8_t *bytes;
	size_t length;
};

/* Read-only classification of a caller-owned, externally serialized file.
 * LEGACY may retain exact V3 bytes. PREPARING admits no canonical I/O.
 * ENABLED carries a validated cold manifest. This does not prove exclusion
 * of older service processes or select a production backend. */
enum reffs_v4_file_format {
	REFFS_V4_FILE_LEGACY,
	REFFS_V4_FILE_PREPARING,
	REFFS_V4_FILE_ENABLED,
};

struct reffs_v4_file_selection {
	enum reffs_v4_file_format format;
	struct reffs_v4_manifest *manifest; /* owned only for ENABLED */
	unsigned int selected_slot;
};

/* legacy_inode means an exact, independently validated old inode record;
 * otherwise inode must be a decoded V4 marker. Legacy bytes cannot overlap
 * a V4 marker or root. On refusal, *result remains unchanged. This is an
 * offline policy helper, not a production I/O admission interface. */
int reffs_v4_file_format_select_offline(
	bool legacy_inode, const struct reffs_v4_inode_record *inode,
	bool v3_sidecar, bool legacy_payload,
	const struct reffs_v4_cold_slot slots[2],
	const struct reffs_v4_cold_object *objects, size_t object_count,
	struct reffs_v4_file_selection *result);

/* Fetch exactly one referenced object. A successful fetch returns borrowed
 * bytes valid until release; release is called once on every successful
 * fetch, including validation refusal. Failed fetches retain their own
 * resources. The provider must bind the exact immutable object key. */
typedef int (*reffs_v4_cold_fetch_fn)(void *context, uint64_t index,
				      uint64_t generation_id,
				      const uint8_t digest[32],
				      const uint8_t **bytes, size_t *length);
typedef void (*reffs_v4_cold_release_fn)(void *context, const uint8_t *bytes,
					 size_t length);

/* objects must be sorted uniquely by (index, generation_id). Validates every
 * present slot and every nonempty reference, including the unselected slot.
 * On success, caller owns *result and frees it with reffs_v4_manifest_free().
 * On refusal, *result and *selected_slot remain unchanged. Offline only. */
int reffs_v4_cold_select(const struct reffs_v4_cold_slot slots[2],
			 const struct reffs_v4_cold_object *objects,
			 size_t object_count, struct reffs_v4_manifest **result,
			 unsigned int *selected_slot);

/* Same slot rules without retaining an array of complete object buffers.
 * At most one fetched object is live inside this function at a time.
 * The caller still owns provider memory, consistency and lifetime. */
int reffs_v4_cold_select_stream(const struct reffs_v4_cold_slot slots[2],
				void *context, reffs_v4_cold_fetch_fn fetch,
				reffs_v4_cold_release_fn release,
				struct reffs_v4_manifest **result,
				unsigned int *selected_slot);

/* Check a previously decoded inode marker against the complete cold root.
 * PREPARING never selects a root. This is an offline consistency helper,
 * not a production admission or durable publication interface. */
int reffs_v4_cold_inode_join(const struct reffs_v4_inode_record *inode,
			     const struct reffs_v4_cold_slot slots[2],
			     const struct reffs_v4_cold_object *objects,
			     size_t object_count,
			     struct reffs_v4_manifest **result,
			     unsigned int *selected_slot);

/* Streaming equivalent with the same PREPARING/ENABLED phase gate. */
int reffs_v4_cold_inode_join_stream(const struct reffs_v4_inode_record *inode,
				    const struct reffs_v4_cold_slot slots[2],
				    void *context, reffs_v4_cold_fetch_fn fetch,
				    reffs_v4_cold_release_fn release,
				    struct reffs_v4_manifest **result,
				    unsigned int *selected_slot);

/* Validation-only counterpart for a PREPARING inode. It checks the same
 * complete root and exact identities, but never admits I/O or changes the
 * inode phase. On refusal, outputs remain unchanged. Offline only. */
int reffs_v4_cold_preparing_validate_stream(
	const struct reffs_v4_inode_record *inode,
	const struct reffs_v4_cold_slot slots[2], void *context,
	reffs_v4_cold_fetch_fn fetch, reffs_v4_cold_release_fn release,
	struct reffs_v4_manifest **result, unsigned int *selected_slot);

#endif
