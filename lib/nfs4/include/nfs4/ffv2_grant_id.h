/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_NFS4_FFV2_GRANT_ID_H
#define _REFFS_NFS4_FFV2_GRANT_ID_H

#include "nfsv42_xdr.h"

/*
 * Isolated allocator for a distinct FFv2 data grant, with seqid zero.
 * The process-lifetime counter is never reset. A caller must still establish
 * a distinct issuer incarnation across process restarts, retain the grant's
 * authorizing identity, and register every advertised member before reply.
 * There is no production LAYOUTGET caller yet.
 *
 * On failure, *out is unchanged. This allocator does not publish a grant.
 */
int ffv2_grant_stateid_next(const stateid4 *layout_stateid, stateid4 *out);

#endif
