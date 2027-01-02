<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# FFv2 current-tip external fixture inputs

Bead `ds-6nc2f`, 2026-12-25. This completes the previously skipped *offline fixture selectors* on Linux StGit tip `af551f77546e743d3da0e46ce530cb9913723911`; it does not qualify a live storage provider. The kernel source was not changed for this work. The strict native image SHA-256 is `773e26ecbb6c970cea94d4ff3ee6d73771ca7b324c3ca657c6f8eaa5d9a364f2`, and the strict UML image SHA-256 is `907235b4ebe7b0a82df67b54bd3388b39a4ca77294f478918129ecfd9268c8ca`.

The native `ffv2_host_head_open_test` was run separately with the explicit disposable-fixture input `nfsd.custody_test_head=unavailable`. It passed, reported `HOST_CLAIM error=-61` (`-ENODATA`), and powered down without a KASAN or kernel-panic report. The ordinary full native store suite still records this selector as skipped because that suite boot had no external input; the separate selected boot is the evidence for its supplied-input path.

On the current strict UML binary, ten fresh boots exercised all six selector names skipped by an input-free UML store suite: head open, media seed, pending seed, media open, media inspect, and media recovery. Every selected KTAP case passed and each UML guest halted. The inputs used new private hostfs roots. The seed, pending, current, inspect, and refusal observations were kept separately. An independent file check matched 64 recorded source/result role digests to the actual role files, checked each per-boot KTAP log and halt, confirmed the current result preserved its prior bytes with the predecessor-frame tip linked into the new frame, and confirmed the pending and ready unavailable refusals. The independent receipt is `independent-check.json` in the packet below.

The [evidence packet](evidence/ffv2-linux-current-host-inputs-20261225.tar.gz) contains the native transcript, all ten UML transcripts and receipts, private source/result role files, the bounded runner scripts, and a checked manifest. Archive SHA-256: `30021de85fcff705d7a96a80e036fc1fd317b3ea599d690bb2818c009b622ce6`; inner manifest SHA-256: `8104d4892f1adccd7afa2ce43a4e792ca18e74f3115c5fad8b6f70f219aac1e9`. The local outputs remain in `/home/loghyr/obj/ffv2-host-inputs-current-20261225/` and `/home/loghyr/obj/ffv2-mapping-stop-session-lifetime-20261225/evidence/native-host-head-unavailable.log`.

These observations exercise input-dependent KUnit paths on disposable media. They do not establish host storage fencing, production custody authority, successful wire locks, live NFS behavior, or permission to promote a repairing DS.
