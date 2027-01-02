<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Proxy COMMIT fixture build correction

Date: 2026-12-24. Bead: `ds-k7q50`. The accumulated branch's host
integration check exposed a fixture-only Clang `-Werror` failure:
`g_captured_creds` was assigned but never read in
`ps_proxy_pipeline_commit_test.c`. The original failure remains in
`/home/loghyr/obj/reffs-spec-split-sync-20261224-build/split-audit-current-tip-ps-tests-build-20261224.log`.

The test shim now marks its unused `creds` argument explicitly and no
longer saves it in unused global state. Its call count and injected `-EIO`
behavior are unchanged. The configured target built with no compiler
override, and `ps_proxy_pipeline_commit_test` passed **11/11** checks.
The passing build and test logs are
`split-audit-proxy-commit-fixture-build-20261224.log` and
`split-audit-proxy-commit-fixture-test-20261224.log` in the same separate
build directory. `git diff --check` passed.

This corrects test compilation only. It does not establish Proxy success
against a live MDS/DS, wire registration migration, or runtime promotion.
