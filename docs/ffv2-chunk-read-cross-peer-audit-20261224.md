<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Split CHUNK_READ source comparison

Date: 2026-12-24. Bead: `ds-6yuo5`. Read-only comparison of the Chunks
draft at `ee0214b7c80b`, Reffs at
`a226b5b8cc3f6a145bbef6d595529ad6bc1959a6`, and Linux NFSD at
`cc7b60d2c5c183bdf4e59e89087d755993b553ab`. No source, build,
test, data, or runtime state changed for this assessment.

## Confirmed source behavior

| Boundary | Reffs | Linux NFSD prototype |
| --- | --- | --- |
| Request count | `lib/nfs4/server/chunk.c` rejects `cra_count > 4096` before store access. | `fs/nfsd/nfs4xdr.c` rejects a count above `NFSD4_FFV2_MAX_ITEMS`; `fs/nfsd/ffv2.c` independently rejects a read count above 4096 before the provider callback. |
| Short result and EOF | `chunk.c` can stop its available-prefix scan at a PENDING chunk after at least one available chunk. The resulting count can be less than requested while EOF remains false because more chunks exist below the store high-water mark. | `fs/nfsd/ffv2.c:nfsd_ffv2_result_valid()` rejects a provider count below the request count unless EOF is true. The provider's committed snapshot normally returns an EOF-bounded prefix. |
| Aggregate payload | Reffs allocates and reads available chunks, then the general `lib/nfs4/server/dispatch.c` response-size check may replace an oversized success with `REP_TOO_BIG`. The read handler has no explicit aggregate `CHUNK_MAX_PAYLOAD_BYTES` check before allocation. | `fs/nfsd/ffv2.c` bounds provider output by `NFSD_FFV2_MAX_PAYLOAD_BYTES`, checks conservative reply room before callback, and validates the copied reply size afterward in `fs/nfsd/nfs4proc.c`. |
| Hole | `chunk.c` forms a zero-filled, checksummed `NOENT` element with zero owner/guard identity. | `fs/nfsd/ffv2_prototype.c` forms the same shape; `fs/nfsd/ffv2.c` validates it before publication. |
| Stored-payload integrity failure | Reffs returns a per-chunk `PAYLOAD_NOT_ATOMIC` with no payload when a stored checksum fails. | The private prototype callback returns top-level `IO` if either stored checksum check fails. It does not produce the draft's per-chunk `PAYLOAD_NOT_ATOMIC` for that case. |

These facts do not show cross-peer interoperability or a live failure.
Linux NFSD is acting as a data server in this comparison, not as the
consumer of Reffs's response. The mismatch is between two server
implementations and the current draft contract.

## Draft decisions needed

The CHUNK_READ operation text says a server may return fewer chunks than
requested and the client must resume the read. The generic bounds section
lists CHUNK_READ among lifecycle operations while disallowing short
processing. The Linux provider-result validator follows the latter shape;
the Reffs pending-prefix path follows the former. `ds-bqpbd` tracks this
conflict. Select one rule, including whether a non-EOF short result is
permitted, before changing either server or claiming conformance.

The CHUNK_READ field description says payload is empty for any non-OK
status, then specifically requires a full-size zero-filled `NOENT`
payload. Both current implementations follow the specific synthetic-hole
rule. The draft should state that `NOENT` is the exception to the
otherwise empty-payload rule. This wording issue does not itself prove a
wire incompatibility between the two implementations.

The generic bounds section also requires a 4 MiB aggregate read payload
limit, but the Reffs read path does not enforce it before allocation.
There is no justified source patch here until the short-result and
response-cap rules are reconciled: a legal oversized read could require
either an entire-request refusal or a bounded prefix, and the draft
currently says both. Linux's conservative pre-callback bound is stronger
than a mere actual-output check; whether that should reject an EOF-short
reply also needs clarification.

Once those choices are explicit, a bounded follow-up can align result
validation, pre-allocation sizing, and the per-chunk integrity status,
with focused offline fixtures for count/EOF, holes, and damaged payload.
The checksum byte-format migration remains separately blocked on exact
canonical request and stored inputs. No successful locks, live DS, repair
activation, or source promotion is implied.
