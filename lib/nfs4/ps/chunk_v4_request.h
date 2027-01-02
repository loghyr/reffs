/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_PS_CHUNK_V4_REQUEST_H
#define _REFFS_PS_CHUNK_V4_REQUEST_H

#include <stddef.h>
#include <stdint.h>

#include "nfsv42_xdr.h"

struct ps_v4_request_checksum {
	uint32_t value_len;
	uint8_t value[64];
};

/* Pure, offline preparation of split-CHUNK request checksums. The active
 * V3 PS transport does not call these helpers. The caller owns the payload
 * and supplies space for every requested chunk. On failure, entries and
 * *entry_count are unchanged. A zero-length payload publishes count zero. */
int ps_v4_request_checksums_write(const CHUNK_WRITE4args *args,
				  uint32_t algorithm,
				  struct ps_v4_request_checksum *entries,
				  size_t capacity, size_t *entry_count);
int ps_v4_request_checksums_repair(const CHUNK_WRITE_REPAIR4args *args,
				   uint32_t algorithm,
				   struct ps_v4_request_checksum *entries,
				   size_t capacity, size_t *entry_count);

/* Allocate a complete request-side checksum4 array from the pure plan.
 * The caller initializes *checksums=NULL and *count=0, and owns the returned
 * array until wire encoding or free. Failure leaves both outputs unchanged.
 * These helpers do not modify the argument or dispatch an RPC. */
int ps_v4_request_checksums_wire_write(const CHUNK_WRITE4args *args,
				       uint32_t algorithm,
				       checksum4 **checksums, uint32_t *count);
int ps_v4_request_checksums_wire_repair(const CHUNK_WRITE_REPAIR4args *args,
					uint32_t algorithm,
					checksum4 **checksums, uint32_t *count);
void ps_v4_request_checksums_wire_free(checksum4 **checksums, uint32_t *count);

#endif
