<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs PS canonical checksum coverage selection seam

Read-only implementation audit for blocked `ds-8a65b`, 2026-12-25. Inputs: Reffs source `e25f098f7d8992c1de273b67dcf752b131ec84b7`, Linux NFSD StGit `af551f77546e743d3da0e46ce530cb9913723911`, and split Chunks `e597788be5336d9e013981427cf61ff0fec32e61`. This note changes no wire format, service, store, source or test result.

## Observed caller seam

`lib/nfs4/ps/chunk_io.c` constructs CHUNK_WRITE and CHUNK_WRITE_REPAIR checksums with `chunk_checksum_pack_data()` over payload bytes. Its CHUNK_READ path calls `chunk_checksum_verify()` over returned payload bytes. These are the retained payload-only semantics, not the split draft's canonical request and response representations. The three public PS helpers receive `checksum_algorithm` from the EC pipeline, along with stateid, filehandle and operation values, but no checksum-coverage version. `ec_mirror` stores the decoded `ffv2m_checksum_algorithm`, and `ec_layout_validate_checksums()` checks only that the algorithm is implemented; it has no coverage-profile or Fletcher4 geometry check. The current layout algorithm ID therefore cannot distinguish an old payload-only peer from a canonical peer using that same algorithm. The pure canonical encoders and digest helper exist separately; they are not wired into these PS operations.

The EC pipeline also has a local-mirror short-circuit: when `em_local` and the listener's `pls_sc_write_fn` or `pls_sc_read_fn` is installed, it uses direct byte-offset callbacks instead of CHUNK_WRITE/CHUNK_READ. Its write path does not carry the owner ID to the callback, and its read path does not receive a CHUNK response checksum. A canonical profile must exclude those shortcuts until they are separately proved to preserve the same generation, publication and verification contract. Routing only remote mirrors through canonical CHUNK would leave a local path outside the selected profile.

## Cutover rule to decide before implementation

Bind one explicit coverage profile to each admitted file/layout and its complete DS peer set before any CHUNK operation. A first, homogeneous canonical-only deployment could use a checked provisioning policy and new-root identity rather than a wire extension, but it must prove that every selected DS and the PS use the same profile for the lifetime of that layout. An old V3/floor-4 layout keeps its old path and retained bytes. A new V4/floor-6 layout needs canonical request checksums, verified stored-generation checks on the DS and canonical response verification on the PS. Neither the algorithm number nor a successful payload-only digest identifies the coverage profile, and a failed canonical check cannot trigger a fallback to payload-only verification.

The selection mechanism is **unassigned**. Candidates include an explicit MDS-to-PS layout capability with versioned storage identities, or a separately checked deployment inventory that admits only a sealed homogeneous group. Neither is established by current XDR. If peers cannot be proven homogeneous for the file, layout admission stays closed. Admission must also check that the selected algorithm fits every chunk geometry the layout can produce; the current supported-algorithm check alone does not prove Fletcher4's word-alignment rule for a short final or Mojette projection. PS call signatures and EC pipeline context need a reviewed way to carry the selected coverage profile; changing only the DS disk format would leave PS requests and read checks on the old representation.

## Offline qualification boundary

On private, disposable peers, independently compare exact request and response canonical bytes with the split draft, including current-versus-accepted guard divergence, synthetic NOENT and NONE. Check profile propagation from file/layout choice through every PS write, repair and read call, including the local-mirror shortcut gate, with no path that chooses coverage from an untrusted response value. Preserve V3 and floor-4 copies and show an old-profile layout still uses their old interpretation. This is a future test plan, not an executed cross-peer result or authorization to activate a canonical writer.
