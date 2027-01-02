<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 device tuple and data-token selection audit

Date: 2026-12-24. Read-only comparison at Reffs `020b54a3f9c0` and core draft `1737533d9a50`. No source or runtime change was made.

The core draft's `sec-ff_device_addr4` and `sec-ffv2_layout` describe `ffv2da_versions<>` as advertised protocol/coupling choices. `ffv2ds_file_info<>` is parallel to that array: entry `i` supplies the filehandle and data stateid for version/coupling tuple `i`. A CHUNK encoding needs a selected NFSv4.2 tuple. Loose coupling uses its tuple's anonymous stateid and synthetic credentials; trusted coupling uses an independently registered data stateid; backend-only coupling uses the backend's own data stateid. The two tight flags can coexist, in which case the trusted binding governs that selected entry. The draft does not make an unselected tuple's bit apply to all file-info entries.

Current Reffs client code is not yet an indexed tuple selector:

- `lib/nfs4/client/mds_layout.c:267-290` copies only `ffv2ds_file_info[0]` into each EC mirror's filehandle and data stateid. Its new pairing check ensures that selected first entry exists, but it does not match it to a selected device-version index.
- `mds_getdeviceinfo()` at `:485-563` extracts the first network address and scans **all** version entries for any NFSv4.2 `FFV2_COUPLING_TRUSTED_STATEID` bit. It reduces the result to `ed_tight_coupled`, without retaining the version index or backend-only state.
- `lib/nfs4/ps/ec_pipeline.c:235-305` propagates that boolean and creates NFSv4.2 DS sessions for v2; no indexed version choice is checked against the file-info array. `ec_chunk_read` and `ec_chunk_write` use the first retained token when the boolean is true and anonymous otherwise.
- `lib/nfs4/server/layout.c:1026-1027,1978` currently emits one device-version and one file-info element in the Reffs MDS path inspected. The multi-tuple gap is therefore a source contract gap, not a measured failure of that single-tuple producer.

For a multi-tuple device, an unselected trusted bit can cause a first-element file-info token to be treated as trusted. A backend-only first or sole tuple has no represented backend model and would be routed toward the anonymous path. This audit does not claim a successful data operation in either case; the receiving DS's admission policy is a separate gate. It does establish that the client cannot claim split-draft tuple selection or backend-only semantics from the present boolean.

Next bounded implementation prerequisite: select one supported tuple index per device and preserve its protocol version, coupling flags, filehandle, and data stateid as one unit. Validate array cardinality and selected index before I/O; refuse unsupported backend-only and ambiguous choices until their authorization model exists. Offline fixtures should include a one-tuple loose case, a one-tuple trusted case, backend-only refusal, missing/extra file-info entries, mixed loose/trusted orderings, and a version without CHUNK support. Keep the current trusted-control negotiation hold and loose CHUNK admission hold; tuple selection alone enables neither.

Unresolved: this audit did not establish a deployment policy for choosing among multiple usable tuples, nor whether retained external layouts advertise mixed tuples. A policy decision is needed before a client can choose between loose and trusted options rather than refusing ambiguity.
