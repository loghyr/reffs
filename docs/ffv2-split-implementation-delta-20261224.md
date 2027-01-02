<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 split: implementation delta (2026-12-24)

This is an implementation audit, not a conformance claim. The source
input is `/home/loghyr/Documents/ietf/ffv2-split.txt`: the earlier
three-document set became 13 documents in six dependency groups. Base
revision `-10` and Chunks `-00` form the core; the trusted-stateid
protocol and encoding family are separate prerequisites. Proxy Server
and Delta Writes depend on the core, while the core does not depend on
them.

## Source identities

| Group | Repository | Commit |
| --- | --- | --- |
| Requirements | flexfiles-v2-requirements | `40703f7e1497` |
| Control | trusted-stateids | `a3e6e8fde121` |
| Encoding | flexfiles-v2-encoding-registry | `35fc77bde50d` |
| Encoding | flexfiles-v2-rs-vandermonde | `b8ad882877d3` |
| Encoding | flexfiles-v2-mojette | `3f818f914f98` |
| Encoding | flexfiles-v2-passthrough | `250b0566651b` |
| Encoding | flexfiles-v2-replicated | `d77728a3f71f` |
| Encoding | flexfiles-v2-xor-parity | `53667748fbf7` |
| Encoding | flexfiles-v2-linux-md-raid | `4989be838de5` |
| Core | flexfiles-v2 | `1737533d9a50` |
| Core | flexfiles-v2-chunks | `ee0214b7c80b` |
| Extension | flexfiles-v2-proxy-server | `375e6188a2f5` |
| Extension | flexfiles-v2-delta-writes | `3e8de71edfd8` |

The Reffs working baseline is `872381182c8e` (2026-10-05), with its
FFv2 XDR last edited on 2026-08-22. The Linux NFSD working baseline
was `fdb0f50b0a6f` (2026-12-23). Neither implementation pins one
specific draft commit; code and spec baselines therefore cannot be
equated merely by date. This audit compared the named declarations and
relevant change history directly.

## Applied here

- Reffs XDR now names `NFS4ERR_TRUST_REQUIRED` (10112), both
  EXCHANGE_ID feature bits (`0x00080000` and `0x00400000`), and the
  `PROXY` and `UNAVAILABLE` data-server flags (`0x10` and `0x20`).
  The two control stateid member names follow the standalone draft;
  their wire types and order did not change.
- The Reffs client returns the grant to the metadata server if a v2
  layout contains a proxy, unavailable, or unknown data-server flag.
  It cannot yet honor that position's semantics and does not count
  such an entry as an ordinary data server.
- Reffs now records the EXCHANGE_ID response bits and refuses to use
  the anonymous TRUST_STATEID probe unless the request and response
  both include the data-server role and both new feature bits. An
  unexpected successful probe does not establish capability. The
  current legacy control session requests the old role, so this
  deliberately holds trusted coupling pending a full session migration.
- Reffs CHUNK_READ now returns an empty successful EOF for an empty
  store or a chunk index at or beyond its high-water mark, and computes
  EOF against that high-water mark rather than allocated capacity. A
  hole within that range is returned as a checksummed synthetic zero
  chunk with `NOENT` on the element, while the operation succeeds.
- The Reffs PS CHUNK_READ caller now accepts the full-size, zero-filled
  `NOENT` hole and rejects other per-chunk statuses and malformed
  lengths before counting or copying an entry as a usable shard.
- The Linux tree names FFv2 status values through 10112 in the local
  XDR, generated enum, and decoder, and names both feature bits in the
  UAPI header. Its existing EXCHANGE_ID argument mask still rejects
  requests for these bits; no support is advertised. The private lock
  record's 10099 value is checked against the public status name.

## Remaining implementation work

1. **Trusted-stateid negotiation and control identity.** The new
   control-purpose clientid requests `USE_PNFS_DS`,
   `USE_PNFS_CONTROL`, and (for the three trusted operations)
   `USE_TRUST_STATEID`; it checks both acknowledgments and the returned
   data-server role. The older Reffs path still requests
   `USE_PNFS_MDS` and uses that old request bit as a server control
   gate. The new probe check prevents it from claiming support.
   Neither Reffs nor NFSD can claim the new
   control protocol from the declarations alone. Authenticated issuer
   authorization, confirmed-clientid immutability, expiry, recovery,
   drain, and custody behavior require separate implementation tests.
2. **Data-token and coupling semantics.** A trusted data token is
   independent of the common layout-control stateid. Chunk capability
   is now independent of tight coupling. Anonymous CHUNK admission
   needs private origin context, whole-file fencing and drain, and
   escrow settlement. Reffs currently advertises NFSv3 for its loose
   v2 data-server path and treats the trusted-stateid probe as the
   tight-coupling selector. That is not a validated loose CHUNK path.
3. **Unavailable positions.** The new flag preserves shard indices
   and requires at least `k` reconstructing usable positions. The
   Reffs client now refuses such a layout; generation and use of
   degraded grants remain unimplemented.
4. **Mojette EOF.** Chunks commit `ee0214b` clarifies that CHUNK_READ
   offsets are chunk indices; reading past a projection end alone
   does not establish `PAYLOAD_LOST`. The Reffs EOF boundary and
   synthetic hole response are now corrected. The full Mojette
   reconstruction and repair rules still need a focused implementation
   check; this patch does not claim them.
5. **Optional extensions.** The Proxy Server and Delta Writes drafts
   own additional XDR declarations and changed mixed-encoding and
   loose-coupling behavior. The existing Reffs proxy path and absent
   CHUNK_XOR_DELTA path have not been qualified against them.
6. **Checksum coverage and retained data.** The author has resolved
   the CHUNK_WRITE guard ambiguity by separating a client-computable
   *request checksum* over canonical per-chunk request metadata and
   payload from a *stored checksum* computed by the data server after
   it assigns the new guard, over the actual stored header and payload.
   CHUNK_READ verification uses the stored representation. The draft
   still needs exact field selection, order, encoding, lengths, and
   checksum-field treatment for both inputs before implementation.
   Reffs `chunk_checksum_pack_data()` and `chunk_checksum_verify()`
   currently take payload bytes alone; the PS write path and DS read
   path call them that way. Linux NFSD's private store
   `nfsd_ffv2_store_checksum_valid()` also hashes only `content`, and
   its prototype read/write paths use that helper. The CHUNK_READ
   synthetic-hole response also uses payload-only coverage.
   Changing the calculation on one side would reject existing persisted
   checksums and break its peer. A complete migration needs a
   compatibility policy for retained chunks and coordinated writer,
   store, and reader changes. The request checksum rule must also cover
   CHUNK_WRITE_REPAIR; the stored rule must say how synthetic EMPTY
   chunks are represented. No new checksum conformance is claimed.
7. **Terminal read status propagation.** The caller now refuses
   `PAYLOAD_NOT_ATOMIC` and `PAYLOAD_LOST` entries rather than treating
   either as a shard. It currently collapses both to `-EIO`; a later
   end-to-end change must preserve the terminal `PAYLOAD_LOST` meaning
   through the EC and NFS result paths without turning ordinary shard
   failures into terminal loss.
8. **Client-tag scope resolved.** The author clarified that the
   standalone trusted-stateids draft's zero tag applies to its RFC
   8435/v1 Flexible File binding and the capability probe. Its generic
   field permits a consuming specification to define a nonzero tag.
   FFv2 does exactly that: `tsa_client_id` is the nonzero
   `ffv2m_client_id`, checked against CHUNK writer fields. Reffs
   currently sends `ffv2_writer_id()` and compares it on CHUNK
   operations, so no code change follows from this clarification.
   The standalone draft should qualify the phrase "Flexible File
   binding" as the RFC 8435/v1 binding to remove the apparent conflict.

None of the declaration changes enables wire LOCK/UNLOCK, a trusted
control session, a new loose-coupling path, or runtime qualification.
Keep those paths held until the corresponding semantics and tests pass.

## Checks

`rpcgen -h` and `rpcgen -c` parsed the updated Reffs XDR. The Reffs
build passed with the installed `xdr_parser` module exposed through
`PYTHONPATH`. Its default build hit an existing clang warning in
`lib/io/handler.c`; the passing build disabled warning-as-error for
that build only. `trust_stateid_test`,
`getdeviceinfo_notify_test`, `mds_compound_test`, and `chunk_test` passed (4/4
selected executables). The focused `ec_pipeline_dispatch_test` passed
7/7 cases after the per-chunk status change when run directly.
`make check TESTS=ec_pipeline_dispatch_test` still builds every PS test
binary and stopped on an inherited unused-global warning in
`ps_proxy_pipeline_commit_test.c` under the default warning-as-error
flags; it did not run the selected test. The native Linux `fs/nfsd/`
subtree built after placing temporary compiler files on `/home` to
avoid the separate `/tmp` user quota. A 14-value source/header/decoder
consistency check and `checkpatch.pl --strict` passed. The installed
`xdrgen` 0.4.4 could not parse this tree's `pragma header` syntax, so
the two affected generated files were updated in lockstep and checked
directly; regeneration with a compatible generator remains a tooling
follow-up.
