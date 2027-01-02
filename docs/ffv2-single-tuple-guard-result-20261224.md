<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 single-tuple guard: offline result

Bead `ds-xxsdb`; 2026-12-24. Reffs client-only change. No Linux source, data server, or live runtime changed.

The client currently selects file-info element zero. It now refuses a v2 layout data-server entry unless that file-info array has exactly one entry and a nonempty representable filehandle. After GETDEVICEINFO, it requires exactly one advertised device-version tuple, NFSv4.2, with either loose or trusted coupling. The trusted bit may coexist with the backend tight bit; backend-only, unknown coupling bits, and unsupported versions return `ENOTSUP` before a DS session is created. This preserves the filehandle/stateid and coupling decision at the same tuple index without inventing a policy for multiple choices.

Validation in `/home/loghyr/obj/reffs-spec-split-sync-20261224-build`:

- Ordinary Reffs build: PASS (`/home/loghyr/obj/reffs-tuple-guard-build-20261224.log`).
- Unit tuple-policy fixture: 7/7 PASS, including one supported loose/trusted/both case and backend-only, unknown-bit, unsupported-version, multiple-tuple, and absent-array refusals (`/home/loghyr/obj/reffs-tuple-guard-client-test-20261224.log`).
- Synthetic layout-to-proxy READ fixture: 11/11 PASS; a second file-info entry is refused before device resolution, alongside existing data-token and geometry checks (`/home/loghyr/obj/reffs-tuple-guard-proxy-test-20261224.log`).
- `git diff --check`: PASS before commit.

Limit: the policy helper and synthetic layout decoder are tested separately; no live GETDEVICEINFO or DS session was exercised. The split draft permits valid multi-tuple and v2 PASSTHROUGH/NFSv3 configurations, which this client's current v2 CHUNK-oriented session path does not implement. This guard refuses those choices rather than treating them as anonymous. Trusted-control negotiation and loose CHUNK admission remain held independently.
