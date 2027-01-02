<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK checksum refusal and result-shape audit

Date: 2026-12-24. Bead: `ds-jy5w6`. Chunks draft
`e597788be5336d9e013981427cf61ff0fec32e61`; Reffs source
`79e7589530687577daf1f90d022b06a066436a8c`; Linux NFSD source
`9c74f9843a3dcd1f6ca0c48d0357624fcf714413`. Read-only
comparison; no source, build, test, or runtime change for this Bead.

## Published rule and current paths

Chunks lines 6968-6985 permit an empty `cwa_checksums` array, but
require the data server to compute and persist a stored checksum
anyway. A nonempty array has one value per chunk, with the layout
algorithm. A checksum **value mismatch** is `NFS4ERR_IO` in that
chunk's `cwr_block_status` slot. The per-block section at lines
7172-7204 says a structurally valid call returns top-level NFS4_OK,
counts only accepted chunks, and reports each local refusal in its
slot. Lines 6995-7005 also specify a zero-byte WRITE that succeeds
with `cwr_count=0`. REPAIR says its checksum-array semantics match
WRITE (around lines 7453-7458), but its wire operation remains held
in the Linux prototype.

| Case | Reffs | Linux NFSD prototype |
|---|---|---|
| Bad checksum value | `lib/nfs4/server/chunk.c:684-695` uses payload-only `chunk_checksum_verify()` in shared prevalidation and returns `NFS4ERR_INVAL`; `nfs4_op_chunk_write()` returns that as top-level `cwr_status` before creating result arrays (`:848-856`). REPAIR uses the same helper (`:3043-3055`). This differs in both coverage and status location/value. | `fs/nfsd/ffv2_store.c:4985-4988` combines checksum validity with other `-EINVAL` preconditions. `ffv2_prototype.c:1035-1055,1223-1228` maps that failure to per-block `nfserr_inval`, while `nfs4xdr.c:7195-7215` encodes count 0 and the one block status. The bad-value case is not separated from malformed metadata, so it does not return the draft's per-block IO. |
| Empty request-checksum array | Reffs allows zero checksums in `chunk_write_validate_payload()` (`chunk.c:633-637`), but copies no stored value into a new block (`:1119-1149`); the later read skips a meaningful stored check. This differs from the draft's mandatory stored computation. | Decoder requires exactly one checksum entry and returns NOTSUPP for count 0 within the supported item bound (`fs/nfsd/nfs4xdr.c:2834-2855`). This branch does not implement the draft's empty-array form. |
| Per-block continuation | Reffs allocates arrays on a valid request, but the common checksum pass can reject the entire call before those arrays (`chunk.c:823-856`). The later store path also uses operation-wide refusals for some preconditions. | Decoder and callback currently support one chunk only (`nfs4xdr.c:2799-2810,2834-2855`; `nfs4proc.c:4285-4297`). A one-slot result can express a refusal, but it does not establish multi-chunk continue-and-report behavior. |
| Zero-byte WRITE | Reffs prevalidation rejects `chunks_len == 0` (`chunk.c:610-620`). | The decoder requires one owner and one checksum entry; the store's geometry check rejects a zero content length (`ffv2_store.c:4980-4985`, `:1612-1619`). The draft's zero-chunk success is not implemented by this prototype. |
| REPAIR wire exposure | Reffs has the shared validation mismatch above. | `nfs4proc.c:4460-4467` routes CHUNK_WRITE_REPAIR to the terminal NOTSUPP callback. Its decoder exists, but no production repair result is exposed. |

The distinction between malformed request structure, a valid request
with one bad checksum value, and a local storage/guard failure needs
an agreed result contract before refactoring the shared Reffs helper
or Linux store checker. In Reffs, canonical verification needs owner
IDs and guard fields that the current helper does not receive, and
its current call occurs before owner-array shape validation. In Linux,
the single boolean checksum checker merges invalid algorithm/length
and digest mismatch. The separate CHUNK result-shape/short-read
decision in `ds-bqpbd` should consume this map; this report does not
choose a new status, change a wire encoder, or claim live behavior.
