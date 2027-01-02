#!/usr/bin/env python3

# SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
# SPDX-License-Identifier: AGPL-3.0-or-later

"""Deterministic controls for isolated data-grant transaction decisions."""

from dataclasses import replace
import unittest

from ffv2_data_grant_model import Identity, Registry


def identity(token=b"grant-rw", mode="RW", members=("ds-a", "ds-b")):
    return Identity(token, b"common-layout", b"file-birth", "principal",
                    b"issuer-incarnation", 0x1234, mode, members)


class GrantModelTest(unittest.TestCase):
    def setUp(self):
        self.registry = Registry()

    def register_all(self, token=b"grant-rw"):
        grant_identity = self.registry.grants[token].identity
        self.registry.register_result(token, "ds-a", "ACCEPTED",
                                      grant_identity)
        self.registry.register_result(token, "ds-b", "ACCEPTED",
                                      grant_identity)
        self.registry.registrations_complete(token)

    def test_complete_registration_precedes_exact_body_publication(self):
        grant = self.registry.prepare(identity(), 100)
        with self.assertRaisesRegex(ValueError, "registration incomplete"):
            self.registry.registrations_complete(b"grant-rw")
        self.assertEqual(grant.phase, "PREPARED")
        self.registry.register_result(b"grant-rw", "ds-a", "ACCEPTED",
                                      grant.identity)
        with self.assertRaisesRegex(ValueError, "registration incomplete"):
            self.registry.registrations_complete(b"grant-rw")
        self.registry.register_result(b"grant-rw", "ds-b", "ACCEPTED",
                                      grant.identity)
        self.registry.registrations_complete(b"grant-rw")
        for token, members in ((b"wrong", ("ds-a", "ds-b")),
                               (b"grant-rw", ("ds-a",)),
                               (b"grant-rw", ("ds-b", "ds-a"))):
            with self.subTest(token=token, members=members):
                with self.assertRaisesRegex(ValueError, "body differs"):
                    self.registry.publish(b"grant-rw", token, members)
                self.assertEqual(grant.phase, "READY")
        self.registry.publish(b"grant-rw", b"grant-rw", ("ds-a", "ds-b"))
        self.assertEqual(grant.phase, "ACTIVE")

    def test_partial_registration_requires_all_possible_withdrawals(self):
        grant = self.registry.prepare(identity(), 100)
        self.registry.register_result(b"grant-rw", "ds-a", "ACCEPTED",
                                      grant.identity)
        self.registry.register_result(b"grant-rw", "ds-b", "REJECTED",
                                      grant.identity)
        with self.assertRaisesRegex(ValueError, "failed"):
            self.registry.registrations_complete(b"grant-rw")
        self.registry.abort(b"grant-rw")
        self.assertEqual(grant.withdrawal, {"ds-a": "PENDING"})
        self.assertEqual(grant.phase, "CLOSING")
        self.registry.withdrawal_result(b"grant-rw", "ds-a", True)
        self.assertEqual(grant.phase, "RETIRED")

    def test_unknown_registration_and_withdrawal_remain_fenced(self):
        grant = self.registry.prepare(identity(), 100)
        self.registry.register_result(b"grant-rw", "ds-a", "UNKNOWN",
                                      grant.identity)
        self.registry.register_result(b"grant-rw", "ds-b", "REJECTED",
                                      grant.identity)
        self.registry.abort(b"grant-rw")
        self.registry.withdrawal_result(b"grant-rw", "ds-a", False)
        self.assertEqual(grant.phase, "FENCED")
        self.assertEqual(self.registry.restart_holds(), (b"grant-rw",))
        self.registry.retry_withdrawal(b"grant-rw", "ds-a")
        self.registry.withdrawal_result(b"grant-rw", "ds-a", True)
        self.assertEqual(grant.phase, "RETIRED")
        self.assertEqual(self.registry.restart_holds(), ())

    def test_pending_callback_is_not_assumed_absent_on_abort(self):
        grant = self.registry.prepare(identity(), 100)
        self.registry.register_result(b"grant-rw", "ds-a", "REJECTED",
                                      grant.identity)
        self.registry.abort(b"grant-rw")
        self.assertEqual(grant.withdrawal, {"ds-b": "PENDING"})
        self.assertEqual(grant.phase, "CLOSING")

    def test_response_discard_after_registration_closes_grant(self):
        grant = self.registry.prepare(identity(), 100)
        self.register_all()
        self.registry.publish(b"grant-rw", b"grant-rw", ("ds-a", "ds-b"))
        self.registry.abort(b"grant-rw")
        self.assertEqual(grant.phase, "CLOSING")
        self.assertEqual(self.registry.restart_holds(), (b"grant-rw",))
        self.registry.withdrawal_result(b"grant-rw", "ds-a", True)
        self.assertEqual(grant.phase, "CLOSING")
        self.registry.withdrawal_result(b"grant-rw", "ds-b", True)
        self.assertEqual(grant.phase, "RETIRED")

    def test_prepublication_failure_withholds_active_record(self):
        grant = self.registry.prepare(identity(), 100)
        self.register_all()
        self.registry.abort(b"grant-rw")
        self.assertEqual(grant.phase, "CLOSING")
        with self.assertRaisesRegex(ValueError, "body differs"):
            self.registry.publish(b"grant-rw", b"grant-rw",
                                  grant.identity.members)
        self.assertEqual(self.registry.restart_holds(), (b"grant-rw",))

    def test_return_one_mode_keeps_other_mode_active(self):
        read = identity(token=b"grant-read", mode="READ")
        rw = identity()
        self.registry.prepare(read, 100)
        self.registry.prepare(rw, 100)
        for grant in (read, rw):
            self.register_all(grant.token)
            self.registry.publish(grant.token, grant.token, grant.members)
        self.assertEqual(self.registry.return_mode(b"common-layout", "READ"),
                         (b"grant-read",))
        self.assertEqual(self.registry.grants[b"grant-read"].phase, "CLOSING")
        self.assertEqual(self.registry.grants[b"grant-rw"].phase, "ACTIVE")
        self.assertEqual(self.registry.restart_holds(),
                         (b"grant-read", b"grant-rw"))

    def test_renewal_cannot_change_binding(self):
        grant = self.registry.prepare(identity(), 100)
        self.register_all()
        self.registry.publish(b"grant-rw", b"grant-rw", grant.identity.members)
        self.registry.renew(b"grant-rw", identity(), 110)
        self.assertEqual(grant.deadline, 110)
        for changed in (replace(identity(), iomode="READ"),
                        replace(identity(), principal="other"),
                        replace(identity(), file_id=b"other-birth"),
                        replace(identity(), members=("ds-a",))):
            with self.subTest(changed=changed):
                with self.assertRaisesRegex(ValueError, "changed"):
                    self.registry.renew(b"grant-rw", changed, 120)
                self.assertEqual(grant.deadline, 110)
        with self.assertRaisesRegex(ValueError, "changed"):
            self.registry.renew(b"grant-rw", identity(), 109)

    def test_duplicate_token_and_member_are_refused(self):
        self.registry.prepare(identity(), 100)
        with self.assertRaisesRegex(ValueError, "reused"):
            self.registry.prepare(identity(), 100)
        with self.assertRaisesRegex(ValueError, "invalid"):
            self.registry.prepare(identity(token=b"new", members=("ds-a", "ds-a")),
                                  100)
        self.registry.register_result(b"grant-rw", "ds-a", "ACCEPTED",
                                      identity())
        with self.assertRaisesRegex(ValueError, "invalid registration"):
            self.registry.register_result(b"grant-rw", "ds-a", "ACCEPTED",
                                          identity())

    def test_registration_must_use_exact_immutable_identity(self):
        grant = self.registry.prepare(identity(), 100)
        for changed in (replace(identity(), token=b"other-token"),
                        replace(identity(), issuer=b"other-incarnation"),
                        replace(identity(), client=0x9999),
                        replace(identity(), iomode="READ"),
                        replace(identity(), file_id=b"other-file")):
            with self.subTest(changed=changed):
                with self.assertRaisesRegex(ValueError, "invalid registration"):
                    self.registry.register_result(b"grant-rw", "ds-a",
                                                  "ACCEPTED", changed)
                self.assertEqual(grant.registration, {})
        self.registry.register_result(b"grant-rw", "ds-a", "ACCEPTED",
                                      grant.identity)

    def test_active_grant_is_held_after_restart_without_custody(self):
        grant = self.registry.prepare(identity(), 100)
        self.register_all()
        self.registry.publish(b"grant-rw", b"grant-rw", grant.identity.members)
        self.assertEqual(self.registry.restart_holds(), (b"grant-rw",))
        self.assertEqual(grant.phase, "ACTIVE")


if __name__ == "__main__":
    unittest.main()
