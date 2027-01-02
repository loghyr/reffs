<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs CHUNK full-RPC reply budget: source-backed plan

Read-only implementation plan for `ds-m07w0`, 2026-12-25. Source is Reffs
`d9a438eb56abfb53cea204469093a039d1399aa4`; split Chunks is
`b1cb243d389a98de09e425f8410907d8044e915a`. No server, source behavior,
build, test, or retained store was changed by this plan.

## Observed accounting boundary

`lib/nfs4/server/session.c` stores `ca_maxresponsesize` in
`ns_maxresponsesize`. The CHUNK success preflights and READ prefix selector in
`lib/nfs4/server/chunk.c` compare `xdr_sizeof(COMPOUND4res)` or an additive
COMPOUND-XDR estimate with that value. The generic successful-operation check
in `lib/nfs4/server/dispatch.c` does the same after executing an operation.
`lib/rpc/rpc.c` constructs the accepted reply later: it allocates a seven-word
base header (including its record marker), adds a computed GSS verifier when
present, then may replace the body with an integrity- or privacy-wrapped body.
The final wire buffer length is `rt_reply_len`. These separate calculations do
not establish that the full RPC reply fits the negotiated session limit. This
is a source-level mismatch, not a claim of an observed live oversize reply.

The issue reaches beyond CHUNK_READ. WRITE, REPAIR, FINALIZE, COMMIT, ROLLBACK,
lock and escrow preflights use a success-shape estimate before mutation. Their
post-operation generic check cannot undo a mutation if the real reply grows
beyond the session limit. An error arm must still encode its own status and
follow its selected XDR union arm; a preflight must not fabricate arrays in a
void arm.

## Required shared contract

1. Define one per-request budget from the negotiated `ca_maxresponsesize` and
   the actual authentication mode. Count the accepted RPC envelope, verifier,
   COMPOUND XDR and any GSS service wrapper. Handle arithmetic overflow and an
   absent/unusable authentication context as a refusal before mutation.
2. The helper must either return a proven maximum COMPOUND-XDR body size for
   the current request or report that no bound is established. A fixed 28-byte
   subtraction covers only the observed base accepted header; it does not
   account for GSS verifier or body wrapping. The current GSS path calls
   `gss_get_mic()` and `gss_wrap()` at reply construction, so their overhead
   cannot be inferred from the ordinary test vectors alone. Any mechanism
   using a GSS size-limit API or an early exact dry run needs a separate
   lifetime and output-size proof.
3. Use that helper in each pre-mutation CHUNK capacity gate, in READ prefix
   selection, and in the generic session check. A non-fitting first READ entry
   returns operation-wide `NFS4ERR_REP_TOO_BIG`; a fitting short prefix may
   succeed. For a mutating operation, capacity refusal precedes mutation.
4. Check the final constructed accepted reply's protocol-counted length
   against the session limit. This is a last assertion/refusal boundary, not
   the primary mutation guard. Determine whether the transport record marker
   counts toward that limit under the RFC before assigning exact integer
   formulas from `rt_reply_len`.

## Focused proof before source acceptance

- Independently compare the encoded `rt_reply_len` with the negotiated budget
  at just-fitting and one-step-too-small boundaries for AUTH_NONE, AUTH_SYS,
  and each enabled RPCSEC_GSS service. Record which modes are built and tested;
  an unavailable GSS mechanism is an untested mode, not a pass.
- Prove the same budget decision is made by the READ prefix selector and final
  dispatcher for identical reply shapes, including a preceding COMPOUND result
  and an operation-wide void error. Preserve the existing ordered prefix and
  zero-progress rules.
- For every mutating CHUNK family that uses this preflight, compare the store
  snapshot before and after an insufficient-budget refusal. Include a control
  that would have changed the snapshot with a sufficient budget, then restore
  the original source and data identities. This is a qualification requirement,
  not an executed test result.

The current focused tests in `lib/nfs4/tests/chunk_test.c` use COMPOUND-XDR
sizes as exact limits. They remain valuable for prefix arithmetic, but do not
establish full-RPC conformance. The older V3 bytes and accepted references stay
unchanged until the shared contract and its proof are implemented separately.
