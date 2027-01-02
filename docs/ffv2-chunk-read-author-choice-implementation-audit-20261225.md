<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# CHUNK_READ implementation audit after author choices

Date: 2026-12-25. Bead: `ds-6whle`. Read-only source review at Reffs `8b92c4fc758c7f90babec784ffaa8d380184b73b` and Linux NFSD `2aded5e850ced218808ddebcbfe0552f3c726a65`. No source or draft changed for this audit.

## Author decisions now available

Tom permits a successful CHUNK_READ short prefix before EOF, including zero when no chunk is ready, and requires the client to continue from the returned count. The existing XDR union remains: top-level NFS4_OK contains per-block arrays, while a default top-level error has only its status, except expressly defined special error payloads. Full cardinality applies to per-block failures **within NFS4_OK**. A session `ca_maxresponsesize` overflow uses `NFS4ERR_REP_TOO_BIG`; the draft's existing `TOOSMALL` sentence is a separate correction. These decisions have not yet been published as corrected draft prose in this checkout.

## Current source map

| Boundary | Current behavior | Remaining work |
| --- | --- | --- |
| Reffs PS client | `ec_pipeline.c:665-713` continues a successful positive prefix at the next block and byte offset, moves owner/guard output positions, and bounds zero-progress retries. `chunk_io.c:797-804` refuses premature EOF for a requested complete shard. | Focused host suites pass; live interop and all encodings remain separate qualification. |
| Reffs server | `server/chunk.c:1440-1465` selects by availability/count and allocates the entire selected array. It has no 4 MiB aggregate reply-payload gate or prospective session-size measurement before per-entry payload allocation. It sets EOF from returned count and high-water at `1620-1622`. | Preselect a bounded in-order prefix, count synthetic holes and XDR overhead, and measure/upper-bound the preceding COMPOUND results before payload allocation. A one-entry session overflow now has the chosen `REP_TOO_BIG` status; an entry exceeding the independent 4 MiB aggregate ceiling still needs a compatible nominal-stride rule. |
| Reffs COMPOUND dispatcher | `server/dispatch.c:459-482` measures a completed success and substitutes `REP_TOO_BIG` if it exceeds the negotiated response size. | This fallback occurs after CHUNK_READ payload construction; it is not an allocation preflight or aggregate-payload check. |
| Linux NFSD provider boundary | `fs/nfsd/ffv2.c:4175-4193` rejects `count < request->count` unless EOF. `4435-4441` rejects when the *whole requested count's* conservative bound exceeds available response room, returning `nfserr_toosmall`. | A legal non-EOF prefix from a provider is currently refused; the whole-request bound can prevent a fitting prefix. Distinguish CHUNK_READ from HEADER_READ and select/validate a bounded reply prefix before claiming the new contract. Do not merely remove the short-result validator check while leaving the preflight and encoder unchanged. |
| Linux private prototype | `fs/nfsd/ffv2_prototype.c:738-770` caps to configured max chunks and sets EOF when `count < request->count` or the returned range reaches logical file chunks. | Its present path does not establish general non-EOF prefix support or response-budget shaping. Do not infer cross-peer compatibility from store KUnit alone. |

The Reffs PS continuation source commits `39f2260421bbd91445e0347b88c06520105ce63a` and `637f39ab02d0d624150f72ecb5db4fa3c9e71c74` passed 94/94 ordinary affected checks and 29/29 instrumented dispatch checks; see [result](ffv2-ps-chunk-read-continuation-result-20261225.md). This is a client-side result only. The Linux source was unchanged in this audit.

## Next safe implementation boundary

Keep server reply budgeting and Linux short-result acceptance as separately testable patches. The first server patch needs exact encoded status/shape fixtures for aggregate limit, synthetic hole, preceding COMPOUND room, a fitting prefix, and an unrepresentable first entry. Preserve the old nominal stride on retained Reffs V3 files until a compatible rule is chosen. Linux needs a provider-result fixture that distinguishes non-EOF short success from malformed arrays and checks the encoded result and continuation boundary. Neither patch may relabel payload-only checksums as canonical or claim live DS qualification.

The specification author still owns publication of the corrected short-read, array-cardinality, and session-status prose. The independent nominal-stride compatibility rule and checksum retained-format cutover remain open; this audit does not choose them.
