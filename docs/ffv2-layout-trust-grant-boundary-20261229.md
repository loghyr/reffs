<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 layout and trusted-grant boundary (source assessment)

Source examined: Reffs `89df15fa5046f1460047779bf2a02b5332ac0857`; local split Trusted Stateids draft, SHA-256 `784cb1dfb6bf779bb11493fca3d3bdb7a11df28a724d7c8c4f5af7cd405be186`. This is a read-only assessment. No layout, DS, or wire behavior changed.

## Required contract

The draft's `sec-flex-stateid` requires a trusted data stateid for each independent data-access grant, with `other` different from the common layout stateid. The common layout stateid remains one per client/file/layout-type scope. Each data grant retains its authorizing identity, iomode, filehandle/device mapping and layout-control association. A changed iomode or principal cannot renew an existing trusted stateid (`sec-registration`); it needs a new grant. `sec-flex-grant` requires successful TRUST_STATEID registration for every returned stripe member, or omission of a complete mirror under the durability policy. If no permissible layout remains, LAYOUTGET returns LAYOUTTRYLATER and unused registrations are withdrawn.

## Current source path

* `lib/nfs4/server/layout.c:1495-1540` finds or creates one **layout** stateid for a client and inode. `:3049-3061` reuses it for READ and RW requests; `:3126-3136` advances its sequence and packs it as `layout_stid`.
* `:2151-2158` puts either a prototype member's configured stateid or `layout_stid` into `ffv2fi_stateid`. `:3201` puts `layout_stid` in the common LAYOUTGET result. In the non-prototype tight path, the two `other` values are therefore identical. In the prototype path, the body can use a configured member token while the fan-out still registers `layout_stid` (`:3298-3310`). The code does not demonstrate a match between those two values.
* `:3256` marks the requested mode on the common layout stateid before the fan-out. `:3300-3312` sends the same `layout_stid` with the current request's iomode. A later request of the other mode attempts to change the immutable iomode on the DS entry. A separate trusted token is needed; creating a second common layout stateid would violate the draft's common-control-state rule and would require changes to callers that assume one (`:3583-3601`, `:4185-4213`).
* `:2272-2291` treats a failed fan-out as success and claims an anonymous-stateid fallback; `:3373-3377` likewise succeeds when allocation or setup fails. The DS CHUNK path requires a trusted token, so that fallback does not establish an FFv2 CHUNK grant. The resume path does not retract the already built response or published mode bit. A failed partial fan-out can also leave registrations on some members.
* `:4369-4440` finds an arbitrary layout stateid for LAYOUTERROR trust-gap recovery and re-registers it with RW iomode. That path does not select an identity-specific data grant or preserve a READ-only iomode. The associated revoke helper similarly targets the common layout stateid.

## Implementation boundary

The next implementation needs a distinct data-grant record keyed by the authorizing identity and mode, associated with the common layout-control state, with its own `other`, expiry, and exact member/filehandle set. LAYOUTGET must choose the record before encoding the body and register that same token and immutable attributes on every returned tight-coupled member. It must not publish a successful layout until registration is complete. A failed or partial registration needs a response and state cleanup path plus withdrawal of any newly registered members. LAYOUTRETURN, LAYOUTERROR, lease renewal, recall, and revocation need to address every affected data grant, not an arbitrary common layout stateid. The existing prototype-member tokens need an explicit ownership and registration rule before they can be treated as those records.

This assessment does not establish the concurrency, durable-retirement or rollback design for that record. In particular, it does not prove that a failed partial fan-out can be safely cleaned by changing only the resume status. No source patch is authorized by this assessment alone. The existing FFv2 trusted-grant path should not be described as split-draft conformant or runtime qualified.
