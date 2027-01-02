<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Trusted CHUNK admission at the expiry boundary

Reffs CHUNK authorization now refuses a trust entry when the sampled monotonic time is **equal to** its retained deadline, matching the split Trusted Stateids draft's conservative comparison. The proxy short-circuit path already used this inclusive comparison. The code change is restricted to `chunk_check_trusted_stateid()` in `lib/nfs4/server/chunk.c`.

The existing trust suite passed 76/76 ordinary and 76/76 with Clang ASan/UBSan. Its expired-entry fixture exercises a past deadline; it does not force a clock sample equal to the deadline. The exact-boundary claim here follows from the source comparison, not a deterministic equality execution. Build, link and test logs are retained privately under `evidence/reffs-trust-admission-boundary-20261229/` in reffs-docs.

This does not change the DS-side automatic renewal scan, reaper retirement, issuer-wide recovery, or the absence of restart-persistent expiration history. It does not qualify FFv2 trusted layout issuance or live CHUNK admission.
