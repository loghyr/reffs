<!-- SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> -->
<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# Reffs NFSv3 DS READ continuation

Date: 2026-12-28. Bead: `ds-1d57x`.

The Reffs client-side `ds_read()` now requires an NFS3_OK reply's count to
equal its XDR data length and not exceed the requested count. A short
non-EOF reply advances the offset and requests the remainder. A true EOF
returns the exact short count. Zero progress without EOF, inconsistent
lengths, RPC/NFS errors, and continuation offset overflow refuse.
`*nread` stays zero on error, including after partial buffer mutation.

This follows [RFC 1813, READ procedure](https://www.rfc-editor.org/rfc/rfc1813.html#section-3.3.6),
which distinguishes a short non-EOF response from EOF and directs a client
to continue reading for the remainder. Each continuation must make
progress, so the loop has at most the requested byte count in RPCs; a
server returning one byte per reply could still make that count large.

Seven synthetic tests exercise the actual `ds_read()` through a stack RPC
client, checking offsets and counts across continuation, EOF, malformed
replies, partial-then-error, and overflow. The focused suite passed
**45/45** ordinary and ASan/UBSan with leak detection and UBSan
halt-on-error. `git diff --check` and focused source review found no
blocker.

No network DS was contacted. This updates the Reffs client/demo I/O
wrapper; it does not implement PASSTHROUGH multi-copy fanout or Linux
kernel DS repair. Logs are under
`/home/loghyr/obj/reffs-ds-read-continuation-20261228`.
