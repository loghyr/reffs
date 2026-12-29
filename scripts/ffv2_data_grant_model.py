#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""EXPERIMENTAL in-memory fixture for FFv2 data-grant publication.

This models decisions at an MDS boundary, not RPC delivery, durable custody,
concurrent callbacks, or a production LAYOUTGET implementation. An unresolved
registration or withdrawal is retained as a fence, never treated as absence.
"""

from dataclasses import dataclass, field


@dataclass(frozen=True)
class Identity:
    token: bytes
    layout_id: bytes
    file_id: bytes
    principal: str
    issuer: bytes
    client: int
    iomode: str
    members: tuple[str, ...]


@dataclass
class Grant:
    identity: Identity
    deadline: int
    phase: str = "PREPARED"
    registration: dict[str, str] = field(default_factory=dict)
    withdrawal: dict[str, str] = field(default_factory=dict)


class Registry:
    def __init__(self):
        self.grants: dict[bytes, Grant] = {}

    def prepare(self, identity: Identity, deadline: int) -> Grant:
        if not isinstance(identity.token, bytes) or not identity.token or \
           not isinstance(identity.layout_id, bytes) or \
           not identity.layout_id or not isinstance(identity.file_id, bytes) or \
           not identity.file_id or identity.iomode not in ("READ", "RW") or \
           not identity.members or len(set(identity.members)) != len(identity.members) or \
           not all(isinstance(member, str) and member for member in identity.members) or \
           not isinstance(deadline, int) or deadline < 0 or \
           identity.token in self.grants:
            raise ValueError("invalid or reused data-grant identity")
        grant = Grant(identity, deadline)
        self.grants[identity.token] = grant
        return grant

    def register_result(self, token: bytes, member: str, result: str,
                        sent_identity: Identity):
        grant = self.grants[token]
        if grant.phase != "PREPARED" or member not in grant.identity.members or \
           member in grant.registration or sent_identity != grant.identity or \
           result not in ("ACCEPTED", "REJECTED", "UNKNOWN"):
            raise ValueError("invalid registration result")
        grant.registration[member] = result

    def registrations_complete(self, token: bytes):
        grant = self.grants[token]
        if grant.phase != "PREPARED" or \
           set(grant.registration) != set(grant.identity.members) or \
           any(result != "ACCEPTED" for result in grant.registration.values()):
            raise ValueError("grant registration incomplete or failed")
        grant.phase = "READY"

    def publish(self, token: bytes, body_token: bytes,
                body_members: tuple[str, ...]):
        grant = self.grants[token]
        if grant.phase != "READY" or body_token != token or \
           body_members != grant.identity.members:
            raise ValueError("grant body differs from registered set")
        grant.phase = "ACTIVE"

    def abort(self, token: bytes):
        grant = self.grants[token]
        if grant.phase not in ("PREPARED", "READY", "ACTIVE"):
            raise ValueError("grant cannot be aborted")
        grant.phase = "CLOSING"
        # A pending callback may have reached the DS without an answer.
        for member in grant.identity.members:
            result = grant.registration.get(member, "UNKNOWN")
            if result != "REJECTED":
                grant.withdrawal[member] = "PENDING"
        if not grant.withdrawal:
            grant.phase = "RETIRED"

    def withdrawal_result(self, token: bytes, member: str, confirmed: bool):
        grant = self.grants[token]
        if grant.phase not in ("CLOSING", "FENCED") or \
           grant.withdrawal.get(member) != "PENDING" or \
           not isinstance(confirmed, bool):
            raise ValueError("invalid withdrawal result")
        grant.withdrawal[member] = "CONFIRMED" if confirmed else "UNKNOWN"
        if not confirmed:
            grant.phase = "FENCED"
        elif all(value == "CONFIRMED" for value in grant.withdrawal.values()):
            grant.phase = "RETIRED"

    def retry_withdrawal(self, token: bytes, member: str):
        grant = self.grants[token]
        if grant.phase != "FENCED" or \
           grant.withdrawal.get(member) != "UNKNOWN":
            raise ValueError("no uncertain withdrawal to retry")
        grant.withdrawal[member] = "PENDING"

    def return_mode(self, layout_id: bytes, iomode: str) -> tuple[bytes, ...]:
        selected = tuple(token for token, grant in self.grants.items()
                         if grant.phase == "ACTIVE" and
                         grant.identity.layout_id == layout_id and
                         grant.identity.iomode == iomode)
        for token in selected:
            self.abort(token)
        return selected

    def renew(self, token: bytes, identity: Identity, deadline: int):
        grant = self.grants[token]
        if grant.phase != "ACTIVE" or identity != grant.identity or \
           not isinstance(deadline, int) or deadline < grant.deadline:
            raise ValueError("changed or inactive grant renewal")
        grant.deadline = deadline

    def restart_holds(self) -> tuple[bytes, ...]:
        """No in-memory ACTIVE record itself proves cold custody."""
        return tuple(token for token, grant in self.grants.items()
                     if grant.phase != "RETIRED")
