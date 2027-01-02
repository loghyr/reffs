/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifndef _REFFS_V1_POLICY_TRANSITION_H
#define _REFFS_V1_POLICY_TRANSITION_H

#include "reffs/sb_registry.h"
#include "reffs/v2_policy_codec.h"
#include "reffs/v2_registry_codec.h"

/* Offline, caller-serialized V1 sidecar conversion. Missing .clients with a
 * nonempty saved union is ambiguous and refused; missing with an empty union
 * yields explicit EMPTY mode. A present exact sidecar yields SIDECAR mode and
 * a digest over the resulting V2 record. Outputs are unchanged on failure.
 * No production loader or migration command calls this helper. */
int reffs_v1_policy_stage_at(int dirfd, const struct sb_registry_entry *entry,
			     const uint8_t generation_id[16],
			     struct reffs_v2_policy_record *policy_out,
			     struct reffs_v2_registry_policy_ref *ref_out);

#endif
