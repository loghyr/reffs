/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Unit tests for the DS trust table (trust_stateid.c) and the
 * TRUST_STATEID / REVOKE_STATEID / BULK_REVOKE_STATEID op handlers.
 *
 * Tests cover:
 *   A. Init / fini lifecycle
 *   B. Register and idempotent update
 *   C. Find and reference counting
 *   D. Revoke (single and bulk)
 *   E. trust_stateid_convert_expire
 *   F. TRUST_STATEID op handler (nfs4_op_trust_stateid)
 *   G. REVOKE_STATEID op handler (nfs4_op_revoke_stateid)
 *   H. BULK_REVOKE_STATEID op handler (nfs4_op_bulk_revoke_stateid)
 *   I. CHUNK_WRITE trust validation hook
 *
 * Groups A-E use only the trust table directly.  Groups F-I use a
 * minimal compound mock (see "Compound mock helpers" section) and
 * require nfs4_test_setup() / nfs4_test_teardown() so that
 * nfs4_client_alloc() and the server state are available.
 *
 * The trust table uses liburcu.  RCU thread registration is handled
 * once by reffs_test_run_suite() (CK_NOFORK mode) -- individual
 * setup/teardown fixtures must NOT call rcu_register_thread() again.
 * Groups A-E tear down the trust table between tests via
 * trust_stateid_fini().  Groups F-I rely on nfs4_protocol_deregister()
 * (called by nfs4_test_teardown) to call trust_stateid_fini().
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <netinet/in.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <check.h>
#include <urcu.h>

#include "nfsv42_xdr.h"
#include "reffs/filehandle.h"
#include "reffs/inode.h"
#include "reffs/rcu.h"
#include "reffs/server.h"
#include "reffs/time.h"
#include "reffs/super_block.h"
#include "nfs4/client.h"
#include "nfs4/compound.h"
#include "nfs4/ops.h"
#include "nfs4/trust_stateid.h"

#include "nfs4_test_harness.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

/*
 * make_stateid -- build a stateid4 with a recognisable other[] pattern.
 * The seqid is set to 1 so stateid4_is_special() returns false.
 */
static stateid4 make_stateid(uint8_t fill)
{
	stateid4 s;

	s.seqid = 1;
	memset(s.other, fill, NFS4_OTHER_SIZE);
	return s;
}

/*
 * future_expire_ns -- CLOCK_MONOTONIC deadline 2 seconds in the future.
 *
 * trust_stateid_register()'s expire_mono_ns is a CLOCK_MONOTONIC value;
 * using CLOCK_REALTIME here would produce a semantically wrong value on
 * systems where the clocks have diverged (e.g., post-ntpd step).
 */
static uint64_t future_expire_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec +
	       2000000000ULL; /* +2 s */
}

/* ------------------------------------------------------------------ */
/* Fixtures                                                            */
/* ------------------------------------------------------------------ */

static void setup(void)
{
	ck_assert_int_eq(trust_stateid_init(), 0);
}

static void teardown(void)
{
	trust_stateid_fini();
}

/* ------------------------------------------------------------------ */
/* A. Init / fini                                                      */
/* ------------------------------------------------------------------ */

/*
 * Double fini must not crash -- trust_stateid_fini guards on NULL ht.
 */
START_TEST(test_init_fini_idempotent)
{
	/* setup() already called init; call fini twice. */
	trust_stateid_fini();
	trust_stateid_fini(); /* second call: no-op */
	/* reinit so teardown()'s fini is safe */
	ck_assert_int_eq(trust_stateid_init(), 0);
}
END_TEST

/*
 * find() before init (NULL ht) must return NULL, not crash.
 */
START_TEST(test_find_before_init)
{
	trust_stateid_fini(); /* drop ht */

	stateid4 s = make_stateid(0xAB);
	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_null(te);

	/* reinit so teardown is safe */
	ck_assert_int_eq(trust_stateid_init(), 0);
}
END_TEST

/* ------------------------------------------------------------------ */
/* B. Register                                                         */
/* ------------------------------------------------------------------ */

/*
 * Registering a new stateid returns 0 and the entry is findable.
 */
START_TEST(test_register_basic)
{
	stateid4 s = make_stateid(0x01);
	int ret = trust_stateid_register(&s, 42, 0xCAFE,
					 CHUNK_GUARD_CLIENT_ID_NONE,
					 LAYOUTIOMODE4_RW, future_expire_ns(),
					 "");
	ck_assert_int_eq(ret, 0);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_int_eq(memcmp(te->te_other, s.other, NFS4_OTHER_SIZE), 0);
	ck_assert_uint_eq(te->te_ino, 42);
	ck_assert_uint_eq(te->te_issuer_clientid, 0xCAFE);
	ck_assert_int_eq(te->te_iomode, LAYOUTIOMODE4_RW);
	ck_assert_uint_ne(atomic_load_explicit(&te->te_expire_ns,
					       memory_order_relaxed),
			  0);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_flags,
					       memory_order_relaxed) &
				  TRUST_ACTIVE,
			  TRUST_ACTIVE);
	trust_entry_put(te);
}
END_TEST

/*
 * An exact renewal keeps the original grant and find() returns one entry.
 */
START_TEST(test_register_idempotent)
{
	stateid4 s = make_stateid(0x02);

	ck_assert_int_eq(trust_stateid_register(
		&s, 10, 0xCAFE, CHUNK_GUARD_CLIENT_ID_NONE,
		LAYOUTIOMODE4_READ, future_expire_ns(), ""), 0);
	ck_assert_int_eq(trust_stateid_register(
		&s, 10, 0xCAFE, CHUNK_GUARD_CLIENT_ID_NONE,
		LAYOUTIOMODE4_READ, future_expire_ns(), ""), 0);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_int_eq(te->te_iomode, LAYOUTIOMODE4_READ);
	trust_entry_put(te);
}
END_TEST

START_TEST(test_register_rejects_changed_grant)
{
	stateid4 s = make_stateid(0x92);
	uint64_t expiry = future_expire_ns();

	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, expiry, "alice@REALM"), 0);
	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_RW, expiry + 1, "alice@REALM"), -EINVAL);
	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, expiry + 1, "bob@REALM"), -EINVAL);

	struct trust_entry *te = trust_stateid_find_fh(&s, 7, 41);

	ck_assert_ptr_nonnull(te);
	ck_assert_int_eq(te->te_iomode, LAYOUTIOMODE4_READ);
	ck_assert_str_eq(te->te_principal, "alice@REALM");
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					       memory_order_relaxed), expiry);
	trust_entry_put(te);
}
END_TEST

START_TEST(test_legacy_and_bound_shards_keep_separate_identity)
{
	stateid4 s = make_stateid(0x97);
	uint64_t expiry = future_expire_ns();

	ck_assert_int_eq(trust_stateid_register(&s, 41, 0x110, 0x14,
		LAYOUTIOMODE4_READ, expiry, ""), 0);
	/* The exact filehandle key creates a separate bound shard entry. */
	ck_assert_int_eq(trust_stateid_register_fh(&s, 7, 41, 0x110, 0,
		0x14, LAYOUTIOMODE4_READ, expiry + 1, ""), 0);
	struct trust_entry *te = trust_stateid_find_fh(&s, 0, 41);
	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_sb, 0);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					memory_order_acquire), expiry);
	trust_entry_put(te);
	te = trust_stateid_find_fh(&s, 7, 41);
	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_sb, 7);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					memory_order_acquire), expiry + 1);
	trust_entry_put(te);
	/* An exact legacy renewal still advances its deadline. */
	ck_assert_int_eq(trust_stateid_register(&s, 41, 0x110, 0x14,
		LAYOUTIOMODE4_READ, expiry + 2, ""), 0);
	te = trust_stateid_find_fh(&s, 0, 41);
	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_sb, 0);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					memory_order_acquire), expiry + 2);
	trust_entry_put(te);
	te = trust_stateid_find_fh(&s, 7, 41);
	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					memory_order_acquire), expiry + 1);
	trust_entry_put(te);
}
END_TEST

START_TEST(test_register_keeps_later_deadline)
{
	stateid4 s = make_stateid(0x95);
	uint64_t first = future_expire_ns() + 2000000000ULL;
	uint64_t later = first + 1000000000ULL;

	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, first, ""), 0);
	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, later, ""), 0);
	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, first, ""), 0);
	struct trust_entry *te = trust_stateid_find_fh(&s, 7, 41);

	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					       memory_order_acquire), later);
	trust_entry_put(te);
}
END_TEST

START_TEST(test_register_refuses_expired_deadlines)
{
	stateid4 s = make_stateid(0x96);
	uint64_t past = reffs_now_ns() - 1;
	uint64_t future = future_expire_ns();

	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, past, ""), -EINVAL);
	ck_assert_ptr_null(trust_stateid_find_fh(&s, 7, 41));
	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, future, ""), 0);
	struct trust_entry *te = trust_stateid_find_fh(&s, 7, 41);

	ck_assert_ptr_nonnull(te);
	atomic_store_explicit(&te->te_expire_ns, past, memory_order_release);
	atomic_store_explicit(&te->te_flags, TRUST_PENDING,
			      memory_order_release);
	trust_entry_put(te);
	ck_assert_int_eq(trust_stateid_register_fh(
		&s, 7, 41, 0x110, 0x210, 0x14,
		LAYOUTIOMODE4_READ, future, ""), -ESTALE);
	te = trust_stateid_find_fh(&s, 7, 41);
	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_expire_ns,
					       memory_order_acquire), past);
	ck_assert_uint_eq(atomic_load_explicit(&te->te_flags,
					       memory_order_acquire), TRUST_PENDING);
	trust_entry_put(te);
}
END_TEST

/*
 * Principal is stored and retrievable.
 */
START_TEST(test_register_with_principal)
{
	stateid4 s = make_stateid(0x03);
	const char *principal = "nfs/mds.example.com@EXAMPLE.COM";

	trust_stateid_register(&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), principal);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_str_eq(te->te_principal, principal);
	trust_entry_put(te);
}
END_TEST

/*
 * A principal longer than the stored bound must be refused, not truncated.
 */
START_TEST(test_register_principal_bound)
{
	stateid4 s = make_stateid(0x04);
	char principal[TRUST_PRINCIPAL_MAX + 1];

	memset(principal, 'x', sizeof(principal));
	principal[TRUST_PRINCIPAL_MAX - 1] = '\0';
	ck_assert_int_eq(trust_stateid_register(
		&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
		LAYOUTIOMODE4_RW, future_expire_ns(), principal), 0);
	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_int_eq(strlen(te->te_principal),
			 TRUST_PRINCIPAL_MAX - 1);
	trust_entry_put(te);

	principal[TRUST_PRINCIPAL_MAX - 1] = 'x';
	principal[TRUST_PRINCIPAL_MAX] = '\0';
	ck_assert_int_eq(trust_stateid_register(
		&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
		LAYOUTIOMODE4_RW, future_expire_ns(), principal), -EINVAL);
	te = trust_stateid_find(&s);
	ck_assert_ptr_nonnull(te);
	ck_assert_int_eq(strlen(te->te_principal),
			 TRUST_PRINCIPAL_MAX - 1);
	trust_entry_put(te);
}
END_TEST

/*
 * Two different stateids coexist in the table independently.
 */
START_TEST(test_register_two_entries)
{
	stateid4 s1 = make_stateid(0x11);
	stateid4 s2 = make_stateid(0x22);

	trust_stateid_register(&s1, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_register(&s2, 2, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_READ, future_expire_ns(), "");

	struct trust_entry *te1 = trust_stateid_find(&s1);
	struct trust_entry *te2 = trust_stateid_find(&s2);

	ck_assert_ptr_nonnull(te1);
	ck_assert_ptr_nonnull(te2);
	ck_assert_ptr_ne(te1, te2);
	ck_assert_uint_eq(te1->te_ino, 1);
	ck_assert_uint_eq(te2->te_ino, 2);

	trust_entry_put(te1);
	trust_entry_put(te2);
}
END_TEST

/* One layout stateid may be registered for several shard filehandles. */
START_TEST(test_register_same_stateid_for_multiple_shards)
{
	stateid4 s = make_stateid(0x67);

	ck_assert_int_eq(trust_stateid_register_fh(&s, 7, 41, 0x110, 0x210,
						   0x14, LAYOUTIOMODE4_RW,
						   future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register_fh(&s, 7, 42, 0x110, 0x210,
						   0x14, LAYOUTIOMODE4_RW,
						   future_expire_ns(), ""),
			 0);

	struct trust_entry *te = trust_stateid_find_fh(&s, 7, 41);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
	te = trust_stateid_find_fh(&s, 7, 42);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
	ck_assert_ptr_null(trust_stateid_find_fh(&s, 7, 43));

	trust_stateid_revoke_fh(&s, 7, 41, 0x110);
	ck_assert_ptr_null(trust_stateid_find_fh(&s, 7, 41));
	te = trust_stateid_find_fh(&s, 7, 42);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
}
END_TEST

/* ------------------------------------------------------------------ */
/* C. Find and reference counting                                      */
/* ------------------------------------------------------------------ */

/*
 * find() returns NULL for a stateid that was never registered.
 */
START_TEST(test_find_not_found)
{
	stateid4 s = make_stateid(0xFF);
	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_null(te);
}
END_TEST

/*
 * find() increments the refcount; put() decrements it.
 * The entry must still be findable after put() (creation ref remains).
 */
START_TEST(test_find_refcount)
{
	stateid4 s = make_stateid(0x05);

	trust_stateid_register(&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);

	/* Entry still alive (creation ref remains). */
	struct trust_entry *te2 = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te2);
	trust_entry_put(te2);
}
END_TEST

/*
 * trust_entry_put(NULL) must not crash.
 */
START_TEST(test_put_null)
{
	trust_entry_put(NULL);
}
END_TEST

/*
 * TRUST_ACTIVE flag is set after register.
 */
START_TEST(test_flags_active_after_register)
{
	stateid4 s = make_stateid(0x06);

	trust_stateid_register(&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_uint_ne(atomic_load_explicit(&te->te_flags,
					       memory_order_acquire) &
				  TRUST_ACTIVE,
			  0);
	trust_entry_put(te);
}
END_TEST

/* ------------------------------------------------------------------ */
/* D. Revoke                                                           */
/* ------------------------------------------------------------------ */

/*
 * After revoke(), the entry is no longer findable.
 */
START_TEST(test_revoke_removes_entry)
{
	stateid4 s = make_stateid(0x07);

	trust_stateid_register(&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_revoke(&s);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_null(te);
}
END_TEST

/*
 * Revoking a stateid that was never registered must not crash.
 */
START_TEST(test_revoke_not_found)
{
	stateid4 s = make_stateid(0xDE);

	trust_stateid_revoke(&s); /* must be a no-op */
}
END_TEST

/*
 * Revoking then re-registering the same stateid.other works.
 */
START_TEST(test_revoke_then_reregister)
{
	stateid4 s = make_stateid(0x08);

	trust_stateid_register(&s, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_revoke(&s);
	trust_stateid_register(&s, 2, 0, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_READ, future_expire_ns(), "");

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_ino, 2);
	trust_entry_put(te);
}
END_TEST

/*
 * bulk_revoke with a specific clientid removes only that client's entries.
 */
START_TEST(test_bulk_revoke_by_clientid)
{
	stateid4 s1 = make_stateid(0x30);
	stateid4 s2 = make_stateid(0x31);
	stateid4 s3 = make_stateid(0x32);
	const clientid4 cid_a = 0xAAAA;
	const clientid4 cid_b = 0xBBBB;

	trust_stateid_register(&s1, 1, cid_a, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_register(&s2, 2, cid_a, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_register(&s3, 3, cid_b, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");

	trust_stateid_bulk_revoke_scoped(cid_a, 0);

	struct trust_entry *te1 = trust_stateid_find(&s1);
	struct trust_entry *te2 = trust_stateid_find(&s2);
	struct trust_entry *te3 = trust_stateid_find(&s3);

	ck_assert_ptr_null(te1);
	ck_assert_ptr_null(te2);
	ck_assert_ptr_nonnull(te3);
	trust_entry_put(te3);
}
END_TEST

/*
 * bulk_revoke with clientid 0 clears all entries.
 */
START_TEST(test_bulk_revoke_all)
{
	stateid4 s1 = make_stateid(0x40);
	stateid4 s2 = make_stateid(0x41);
	stateid4 s3 = make_stateid(0x42);

	trust_stateid_register(&s1, 1, 0xAAAA, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_register(&s2, 2, 0xBBBB, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");
	trust_stateid_register(&s3, 3, 0xCCCC, CHUNK_GUARD_CLIENT_ID_NONE,
			       LAYOUTIOMODE4_RW, future_expire_ns(), "");

	trust_stateid_bulk_revoke_scoped(0xAAAA, 0);
	trust_stateid_bulk_revoke_scoped(0xBBBB, 0);
	trust_stateid_bulk_revoke_scoped(0xCCCC, 0);

	ck_assert_ptr_null(trust_stateid_find(&s1));
	ck_assert_ptr_null(trust_stateid_find(&s2));
	ck_assert_ptr_null(trust_stateid_find(&s3));
}
END_TEST

/*
 * bulk_revoke on an empty table must not crash.
 */
START_TEST(test_bulk_revoke_empty)
{
	trust_stateid_bulk_revoke_scoped(0, 0);
	trust_stateid_bulk_revoke_scoped(0xDEAD, 0);
}
END_TEST

/* Bulk revoke matches both the issuing MDS and the target client. */
START_TEST(test_bulk_revoke_scoped_issuer_and_target)
{
	stateid4 same_issuer = make_stateid(0x61);
	stateid4 other_target = make_stateid(0x62);
	stateid4 other_issuer = make_stateid(0x63);

	ck_assert_int_eq(trust_stateid_register_fh(
				 &same_issuer, 0, 1, 0x100, 0x200, 0x11,
				 LAYOUTIOMODE4_RW, future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register_fh(
				 &other_target, 0, 2, 0x100, 0x201, 0x12,
				 LAYOUTIOMODE4_RW, future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register_fh(
				 &other_issuer, 0, 3, 0x101, 0x200, 0x13,
				 LAYOUTIOMODE4_RW, future_expire_ns(), ""),
			 0);

	trust_stateid_bulk_revoke_scoped(0x100, 0x200);
	ck_assert_ptr_null(trust_stateid_find(&same_issuer));
	struct trust_entry *te = trust_stateid_find(&other_target);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
	te = trust_stateid_find(&other_issuer);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
}
END_TEST

/* A zero target clears only the issuing MDS's entries. */
START_TEST(test_bulk_revoke_scoped_zero_target)
{
	stateid4 first = make_stateid(0x64);
	stateid4 second = make_stateid(0x65);
	stateid4 foreign = make_stateid(0x66);

	ck_assert_int_eq(trust_stateid_register_fh(&first, 0, 4, 0x110, 0x210,
						   0x14, LAYOUTIOMODE4_RW,
						   future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register_fh(&second, 0, 5, 0x110, 0x211,
						   0x15, LAYOUTIOMODE4_RW,
						   future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register_fh(&foreign, 0, 6, 0x111, 0x210,
						   0x16, LAYOUTIOMODE4_RW,
						   future_expire_ns(), ""),
			 0);

	trust_stateid_bulk_revoke_scoped(0x110, 0);
	ck_assert_ptr_null(trust_stateid_find(&first));
	ck_assert_ptr_null(trust_stateid_find(&second));
	struct trust_entry *te = trust_stateid_find(&foreign);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
}
END_TEST

/* ------------------------------------------------------------------ */
/* E. trust_stateid_convert_expire                                     */
/* ------------------------------------------------------------------ */

/*
 * Valid future wall-clock expiry maps to a future monotonic deadline.
 */
START_TEST(test_convert_expire_future)
{
	struct timespec wall_ts, mono_ts;

	clock_gettime(CLOCK_REALTIME, &wall_ts);
	clock_gettime(CLOCK_MONOTONIC, &mono_ts);

	uint64_t now_wall =
		(uint64_t)wall_ts.tv_sec * 1000000000ULL + wall_ts.tv_nsec;
	uint64_t now_mono =
		(uint64_t)mono_ts.tv_sec * 1000000000ULL + mono_ts.tv_nsec;

	/* Expire 10 seconds in the future. */
	nfstime4 expire;
	expire.seconds = wall_ts.tv_sec + 10;
	expire.nseconds = (uint32_t)wall_ts.tv_nsec;

	uint64_t deadline =
		trust_stateid_convert_expire(&expire, now_wall, now_mono);

	ck_assert_uint_gt(deadline, now_mono);
	/* Should be roughly now_mono + 10s (within 1s tolerance). */
	ck_assert_uint_gt(deadline, now_mono + 9000000000ULL);
	ck_assert_uint_lt(deadline, now_mono + 11000000000ULL);
}
END_TEST

/*
 * Expiry already in the past returns 0 (rejected; op handler returns
 * NFS4ERR_INVAL rather than registering an already-expired entry).
 */
START_TEST(test_convert_expire_past)
{
	struct timespec wall_ts, mono_ts;

	clock_gettime(CLOCK_REALTIME, &wall_ts);
	clock_gettime(CLOCK_MONOTONIC, &mono_ts);

	uint64_t now_wall =
		(uint64_t)wall_ts.tv_sec * 1000000000ULL + wall_ts.tv_nsec;
	uint64_t now_mono =
		(uint64_t)mono_ts.tv_sec * 1000000000ULL + mono_ts.tv_nsec;

	/* Expire 10 seconds in the past. */
	nfstime4 expire;
	expire.seconds = wall_ts.tv_sec > 10 ? (int64_t)wall_ts.tv_sec - 10 : 0;
	expire.nseconds = 0;

	uint64_t deadline =
		trust_stateid_convert_expire(&expire, now_wall, now_mono);

	ck_assert_uint_eq(deadline, 0);
}
END_TEST

/*
 * Invalid nseconds (>= 1e9) returns 0.
 */
START_TEST(test_convert_expire_invalid_nsec)
{
	nfstime4 expire;
	expire.seconds = 0;
	expire.nseconds = 1000000000u; /* invalid */

	uint64_t deadline = trust_stateid_convert_expire(&expire, 0, 0);

	ck_assert_uint_eq(deadline, 0);
}
END_TEST

/*
 * Max safe value: remaining_ns near UINT64_MAX should not overflow.
 */
START_TEST(test_convert_expire_no_overflow)
{
	/*
	 * Give a future expire that would overflow if added naively.
	 * The function must return UINT64_MAX as the capped value.
	 */
	nfstime4 expire;
	expire.seconds = UINT32_MAX; /* very far future */
	expire.nseconds = 0;

	/* now values that force remaining_ns to be huge */
	uint64_t now_wall = 1000000000ULL; /* 1 second */
	uint64_t now_mono = UINT64_MAX - 10; /* near max */

	uint64_t deadline =
		trust_stateid_convert_expire(&expire, now_wall, now_mono);

	ck_assert_uint_eq(deadline, UINT64_MAX);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Compound mock helpers (Groups F-I)                                  */
/* ------------------------------------------------------------------ */

/*
 * cm_ctx -- minimal compound mock for op-handler tests.
 *
 * Mirrors the rg_ctx pattern from reflected_getattr_test.c but adds
 * a real nfs4_client so nc_exchgid_flags can be set.
 *
 * Usage:
 *   struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);
 *   cm_set_inode(cm, inode);
 *   cm_set_op(cm, 0, OP_TRUST_STATEID);
 *   // fill args ...
 *   nfs4_op_trust_stateid(cm->compound);
 *   // check res ...
 *   cm_free(cm);
 */
struct cm_ctx {
	struct rpc_trans rt;
	struct task task;
	struct compound *compound;
	struct nfs4_client *nc; /* ref held; freed in cm_free */
};

static struct cm_ctx *cm_alloc(unsigned int nops, uint32_t exchgid_flags)
{
	struct cm_ctx *cm = calloc(1, sizeof(*cm));

	ck_assert_ptr_nonnull(cm);

	atomic_store_explicit(&cm->task.t_state, TASK_RUNNING,
			      memory_order_relaxed);
	cm->rt.rt_task = &cm->task;
	cm->rt.rt_fd = -1;

	struct compound *c = calloc(1, sizeof(*c));

	ck_assert_ptr_nonnull(c);
	c->c_rt = &cm->rt;
	c->c_args = calloc(1, sizeof(COMPOUND4args));
	c->c_res = calloc(1, sizeof(COMPOUND4res));
	ck_assert_ptr_nonnull(c->c_args);
	ck_assert_ptr_nonnull(c->c_res);

	if (nops > 0) {
		c->c_args->argarray.argarray_len = nops;
		c->c_args->argarray.argarray_val =
			calloc(nops, sizeof(nfs_argop4));
		ck_assert_ptr_nonnull(c->c_args->argarray.argarray_val);

		c->c_res->resarray.resarray_len = nops;
		c->c_res->resarray.resarray_val =
			calloc(nops, sizeof(nfs_resop4));
		ck_assert_ptr_nonnull(c->c_res->resarray.resarray_val);
	}

	c->c_server_state = server_state_find();
	ck_assert_ptr_nonnull(c->c_server_state);

	/*
	 * Allocate a minimal nfs4_client with the requested
	 * EXCHANGE_ID flags.  verifier and address are synthetic.
	 */
	verifier4 v;
	struct sockaddr_in sin;

	memset(&v, 0x42, sizeof(v));
	memset(&sin, 0, sizeof(sin));
	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = htonl(0x7f000002);
	sin.sin_port = htons(2049);

	cm->nc = nfs4_client_alloc(&v, &sin, 1, 0xCACE0001, 0);
	ck_assert_ptr_nonnull(cm->nc);
	cm->nc->nc_exchgid_flags = exchgid_flags;
	c->c_nfs4_client = nfs4_client_get(cm->nc);

	cm->rt.rt_compound = c;
	cm->compound = c;
	return cm;
}

/*
 * cm_set_inode -- point the mock compound's current FH at inode.
 * The caller's inode ref is borrowed (not transferred).
 */
static void cm_set_inode(struct cm_ctx *cm, struct inode *inode)
{
	struct compound *c = cm->compound;

	super_block_put(c->c_curr_sb);
	c->c_curr_sb = super_block_get(inode->i_sb);

	inode_active_put(c->c_inode);
	c->c_inode = inode;
	inode_active_get(inode);

	c->c_curr_nfh.nfh_sb = inode->i_sb->sb_id;
	c->c_curr_nfh.nfh_ino = inode->i_ino;
}

/*
 * cm_set_op -- point c_curr_op at slot idx with the given opnum.
 */
static void cm_set_op(struct cm_ctx *cm, unsigned int idx, nfs_opnum4 opnum)
{
	ck_assert_uint_lt(idx, cm->compound->c_args->argarray.argarray_len);
	cm->compound->c_args->argarray.argarray_val[idx].argop = opnum;
	cm->compound->c_res->resarray.resarray_val[idx].resop = opnum;
	cm->compound->c_curr_op = (int)idx;
}

static void cm_free(struct cm_ctx *cm)
{
	if (!cm)
		return;
	struct compound *c = cm->compound;

	if (c) {
		server_state_put(c->c_server_state);
		inode_active_put(c->c_inode);
		super_block_put(c->c_curr_sb);
		super_block_put(c->c_saved_sb);
		stateid_put(c->c_curr_stid);
		stateid_put(c->c_saved_stid);
		nfs4_client_put(c->c_nfs4_client);
		free(c->c_args->argarray.argarray_val);
		free(c->c_args);
		free(c->c_res->resarray.resarray_val);
		free(c->c_res);
		free(c);
	}
	nfs4_client_put(cm->nc);
	free(cm);
}

/* ------------------------------------------------------------------ */
/* Fixtures for Groups F-I                                             */
/* ------------------------------------------------------------------ */

static struct super_block *g_op_sb;
static struct inode *g_op_inode;

static void op_setup(void)
{
	/*
	 * nfs4_protocol_register() (called by nfs4_test_setup) already
	 * calls trust_stateid_init().  Do NOT call it here again -- a
	 * double-init creates two trust reaper threads but only one
	 * handle is tracked, causing trust_stateid_fini() to hang for
	 * up to TRUST_REAPER_SCAN_SEC (60 s) waiting for the untracked
	 * thread to time out.
	 */
	nfs4_test_setup();

	g_op_sb = super_block_find(SUPER_BLOCK_ROOT_ID);
	ck_assert_ptr_nonnull(g_op_sb);

	g_op_inode = inode_alloc(g_op_sb, 500);
	ck_assert_ptr_nonnull(g_op_inode);
	g_op_inode->i_mode = S_IFREG | 0640;
}

static void op_teardown(void)
{
	inode_active_put(g_op_inode);
	g_op_inode = NULL;
	super_block_put(g_op_sb);
	g_op_sb = NULL;
	/*
	 * nfs4_protocol_deregister() already calls trust_stateid_fini();
	 * no redundant call needed here.
	 */
	nfs4_test_teardown();
}

/* ------------------------------------------------------------------ */
/* F. TRUST_STATEID op handler                                         */
/* ------------------------------------------------------------------ */

/*
 * A valid TRUST_STATEID from an MDS client registers an entry.
 */
START_TEST(test_op_trust_stateid_ok)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	args->tsa_stateid = make_stateid(0x11);
	args->tsa_pnfs_clientid = 0x123456789ULL;
	args->tsa_client_id = 0x4321;
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	/* expire 30 seconds from now (wall clock) */
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;
	args->tsa_principal.utf8string_len = 0;
	args->tsa_principal.utf8string_val = NULL;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4_OK);

	/* Entry must be findable in the trust table. */
	struct trust_entry *te = trust_stateid_find(&args->tsa_stateid);
	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_issuer_clientid, cm->nc->nc_client.c_id);
	ck_assert_uint_eq(te->te_target_clientid, args->tsa_pnfs_clientid);
	ck_assert_uint_eq(te->te_client_id, args->tsa_client_id);
	trust_entry_put(te);

	cm_free(cm);
}
END_TEST

START_TEST(test_op_trust_stateid_mode_change_is_inval)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);
	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	TRUST_STATEID4res *res =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.optrust_stateid;
	struct timespec now;

	args->tsa_stateid = make_stateid(0x91);
	args->tsa_pnfs_clientid = 0x123456789ULL;
	args->tsa_client_id = 0x4321;
	args->tsa_iomode = LAYOUTIOMODE4_READ;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;
	nfs4_op_trust_stateid(cm->compound);
	ck_assert_int_eq(res->tsr_status, NFS4_OK);

	args->tsa_iomode = LAYOUTIOMODE4_RW;
	args->tsa_expire.seconds++;
	nfs4_op_trust_stateid(cm->compound);
	ck_assert_int_eq(res->tsr_status, NFS4ERR_INVAL);
	struct trust_entry *te = trust_stateid_find_fh(
		&args->tsa_stateid, g_op_sb->sb_id, g_op_inode->i_ino);

	ck_assert_ptr_nonnull(te);
	ck_assert_int_eq(te->te_iomode, LAYOUTIOMODE4_READ);
	atomic_store_explicit(&te->te_expire_ns, reffs_now_ns() - 1,
			      memory_order_release);
	trust_entry_put(te);
	args->tsa_iomode = LAYOUTIOMODE4_READ;
	args->tsa_expire.seconds++;
	nfs4_op_trust_stateid(cm->compound);
	ck_assert_int_eq(res->tsr_status, NFS4ERR_BAD_STATEID);
	cm_free(cm);
}
END_TEST

START_TEST(test_op_trust_stateid_principal_uses_wire_length)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);
	char exact[] = { 'a', 'l', 'i', 'c', 'e' };
	char embedded[] = { 'a', '\0', 'b' };
	struct timespec now;

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);
	cm->compound->c_gss_principal = "mds@REALM";
	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	TRUST_STATEID4res *res =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.optrust_stateid;

	args->tsa_stateid = make_stateid(0x93);
	args->tsa_pnfs_clientid = 0x123456789ULL;
	args->tsa_client_id = 0x4321;
	args->tsa_iomode = LAYOUTIOMODE4_READ;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;
	args->tsa_principal.utf8string_val = exact;
	args->tsa_principal.utf8string_len = sizeof(exact);
	nfs4_op_trust_stateid(cm->compound);
	ck_assert_int_eq(res->tsr_status, NFS4_OK);
	struct trust_entry *te = trust_stateid_find_fh(
		&args->tsa_stateid, g_op_sb->sb_id, g_op_inode->i_ino);

	ck_assert_ptr_nonnull(te);
	ck_assert_str_eq(te->te_principal, "alice");
	trust_entry_put(te);

	args->tsa_stateid = make_stateid(0x94);
	args->tsa_principal.utf8string_val = embedded;
	args->tsa_principal.utf8string_len = sizeof(embedded);
	nfs4_op_trust_stateid(cm->compound);
	ck_assert_int_eq(res->tsr_status, NFS4ERR_INVAL);
	ck_assert_ptr_null(trust_stateid_find_fh(
		&args->tsa_stateid, g_op_sb->sb_id, g_op_inode->i_ino));
	cm_free(cm);
}
END_TEST

/*
 * Without EXCHGID4_FLAG_USE_PNFS_MDS the DS must return NFS4ERR_PERM.
 */
START_TEST(test_op_trust_stateid_not_from_mds)
{
	struct cm_ctx *cm = cm_alloc(1, 0); /* no MDS flag */

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	args->tsa_stateid = make_stateid(0x22);
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4ERR_PERM);

	cm_free(cm);
}
END_TEST

/*
 * EXCHGID4_FLAG_USE_NON_PNFS is what an ordinary NFSv4 client presents,
 * so it must not open the control plane.
 *
 * draft-haynes-nfsv4-flexfiles-v2 sec-tight-coupling-control-session is
 * explicit that the USE_PNFS_MDS check is the sole access control on
 * these operations, and that "a pNFS client connecting to the storage
 * device does not present EXCHGID4_FLAG_USE_PNFS_MDS and therefore
 * cannot invoke them."  Accepting USE_NON_PNFS would hand every client
 * on the data server the ability to register and revoke trust entries.
 *
 * The flags=0 test above does not cover this: no real client sends
 * zero.
 */
START_TEST(test_op_trust_stateid_plain_client_rejected)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_NON_PNFS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	args->tsa_stateid = make_stateid(0x23);
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4ERR_PERM);

	/* Nothing may have been registered. */
	stateid4 stid = make_stateid(0x23);
	struct trust_entry *te = trust_stateid_find(&stid);

	if (te)
		trust_entry_put(te);
	ck_assert_ptr_null(te);

	cm_free(cm);
}
END_TEST

/*
 * The anonymous stateid (capability probe) must return NFS4ERR_INVAL,
 * not NFS4ERR_BAD_STATEID, so the MDS can distinguish "not supported"
 * from "bad stateid".
 */
START_TEST(test_op_trust_stateid_anon_rejected)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	/* anonymous stateid: seqid=0, other=all-zeros */
	memset(&args->tsa_stateid, 0, sizeof(args->tsa_stateid));
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4ERR_INVAL);

	cm_free(cm);
}
END_TEST

/*
 * No current FH must return NFS4ERR_NOFILEHANDLE.
 */
START_TEST(test_op_trust_stateid_no_fh)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);
	/* do NOT call cm_set_inode -- c_curr_nfh stays zero */

	cm_set_op(cm, 0, OP_TRUST_STATEID);

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	args->tsa_stateid = make_stateid(0x33);
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4ERR_NOFILEHANDLE);

	cm_free(cm);
}
END_TEST

/*
 * A past expiry must return NFS4ERR_INVAL.
 */
START_TEST(test_op_trust_stateid_past_expire)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	args->tsa_stateid = make_stateid(0x44);
	args->tsa_pnfs_clientid = 0x44;
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	/* expire at epoch = far in the past */
	args->tsa_expire.seconds = 1;
	args->tsa_expire.nseconds = 0;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4ERR_INVAL);

	cm_free(cm);
}
END_TEST

/*
 * A non-empty tsa_principal from an AUTH_SYS compound (c_gss_principal
 * == NULL) must return NFS4ERR_ACCESS.
 */
START_TEST(test_op_trust_stateid_principal_on_auth_sys)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_TRUST_STATEID);
	/* c_gss_principal stays NULL (AUTH_SYS, the default) */

	TRUST_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.optrust_stateid;
	args->tsa_stateid = make_stateid(0x55);
	args->tsa_pnfs_clientid = 0x55;
	args->tsa_iomode = LAYOUTIOMODE4_RW;
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	args->tsa_expire.seconds = (int64_t)now.tv_sec + 30;
	args->tsa_expire.nseconds = 0;
	args->tsa_principal.utf8string_val = (char *)"nfs/ds@REALM";
	args->tsa_principal.utf8string_len = 12;

	nfs4_op_trust_stateid(cm->compound);

	TRUST_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					  .nfs_resop4_u.optrust_stateid;
	ck_assert_int_eq(res->tsr_status, NFS4ERR_ACCESS);

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* G. REVOKE_STATEID op handler                                        */
/* ------------------------------------------------------------------ */

/*
 * Revoking a registered entry removes it from the trust table.
 */
START_TEST(test_op_revoke_stateid_ok)
{
	/* Pre-register an entry directly. */
	stateid4 stid = make_stateid(0xAA);

	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	ck_assert_int_eq(trust_stateid_register_fh(
				 &stid, g_op_inode->i_sb->sb_id,
				 g_op_inode->i_ino, cm->nc->nc_client.c_id,
				 cm->nc->nc_client.c_id,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 future_expire_ns(), ""),
			 0);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);

	REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oprevoke_stateid;
	args->rsa_stateid = stid;

	nfs4_op_revoke_stateid(cm->compound);

	REVOKE_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.oprevoke_stateid;
	ck_assert_int_eq(res->rsr_status, NFS4_OK);

	/* Entry must be gone. */
	struct trust_entry *te = trust_stateid_find(&stid);

	ck_assert_ptr_null(te);

	cm_free(cm);
}
END_TEST

/* A control session from another MDS must not revoke this entry. */
START_TEST(test_op_revoke_stateid_wrong_issuer_is_noop)
{
	stateid4 stid = make_stateid(0xAD);
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	ck_assert_int_eq(trust_stateid_register_fh(
				 &stid, g_op_inode->i_sb->sb_id,
				 g_op_inode->i_ino, 0xDEAD,
				 cm->nc->nc_client.c_id,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 future_expire_ns(), ""),
			 0);
	struct trust_entry *before = trust_stateid_find(&stid);
	ck_assert_ptr_nonnull(before);
	ck_assert_uint_ne(before->te_issuer_clientid, cm->nc->nc_client.c_id);
	trust_entry_put(before);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.oprevoke_stateid.rsa_stateid = stid;

	nfs4_op_revoke_stateid(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oprevoke_stateid.rsr_status,
			 NFS4_OK);

	struct trust_entry *te = trust_stateid_find(&stid);
	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
	cm_free(cm);
}
END_TEST

/*
 * Revoking without MDS flag must fail with NFS4ERR_PERM.
 */
START_TEST(test_op_revoke_stateid_not_from_mds)
{
	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);

	REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oprevoke_stateid;
	args->rsa_stateid = make_stateid(0xBB);

	nfs4_op_revoke_stateid(cm->compound);

	REVOKE_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.oprevoke_stateid;
	ck_assert_int_eq(res->rsr_status, NFS4ERR_PERM);

	cm_free(cm);
}
END_TEST

/*
 * As above: a plain client (USE_NON_PNFS) must not be able to revoke
 * another client's trust entry.
 */
START_TEST(test_op_revoke_stateid_plain_client_rejected)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_NON_PNFS);
	stateid4 stid = make_stateid(0xBC);

	/* Pre-register the entry the plain client will try to revoke. */
	ck_assert_int_eq(trust_stateid_register(
				 &stid, g_op_inode->i_ino, 0x2222,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 future_expire_ns(), ""),
			 0);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);

	REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oprevoke_stateid;
	args->rsa_stateid = stid;

	nfs4_op_revoke_stateid(cm->compound);

	REVOKE_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.oprevoke_stateid;
	ck_assert_int_eq(res->rsr_status, NFS4ERR_PERM);

	/* The entry must have survived the rejected revoke. */
	struct trust_entry *te = trust_stateid_find(&stid);

	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
	trust_stateid_revoke(&stid);

	cm_free(cm);
}
END_TEST

/* The anonymous capability-probe stateid is invalid for revocation. */
START_TEST(test_op_revoke_stateid_special_stateid)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);

	REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oprevoke_stateid;
	memset(&args->rsa_stateid, 0, sizeof(args->rsa_stateid));

	nfs4_op_revoke_stateid(cm->compound);

	REVOKE_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.oprevoke_stateid;
	ck_assert_int_eq(res->rsr_status, NFS4ERR_INVAL);

	cm_free(cm);
}
END_TEST

/* Other special stateids are malformed revoke targets. */
START_TEST(test_op_revoke_stateid_nonanonymous_special_stateid)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);

	REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oprevoke_stateid;
	args->rsa_stateid.seqid = UINT32_MAX;
	memset(args->rsa_stateid.other, 0xff, NFS4_OTHER_SIZE);

	nfs4_op_revoke_stateid(cm->compound);

	REVOKE_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.oprevoke_stateid;
	ck_assert_int_eq(res->rsr_status, NFS4ERR_BAD_STATEID);

	cm_free(cm);
}
END_TEST

/*
 * No current FH must return NFS4ERR_NOFILEHANDLE.
 */
START_TEST(test_op_revoke_stateid_no_fh)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	cm_set_op(cm, 0, OP_REVOKE_STATEID);

	REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.oprevoke_stateid;
	args->rsa_stateid = make_stateid(0xCC);

	nfs4_op_revoke_stateid(cm->compound);

	REVOKE_STATEID4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					   .nfs_resop4_u.oprevoke_stateid;
	ck_assert_int_eq(res->rsr_status, NFS4ERR_NOFILEHANDLE);

	cm_free(cm);
}
END_TEST

/* REVOKE_STATEID applies only to regular chunked data files. */
START_TEST(test_op_revoke_stateid_directory_rejected)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);
	mode_t saved_mode = g_op_inode->i_mode;

	g_op_inode->i_mode = S_IFDIR | 0755;
	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.oprevoke_stateid.rsa_stateid =
		make_stateid(0xBD);

	nfs4_op_revoke_stateid(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oprevoke_stateid.rsr_status,
			 NFS4ERR_ISDIR);

	g_op_inode->i_mode = saved_mode;
	cm_free(cm);
}
END_TEST

START_TEST(test_op_revoke_stateid_nonchunked_rejected)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);
	uint64_t saved_flags = g_op_inode->i_attr_flags;

	g_op_inode->i_mode = S_IFREG | 0640;
	g_op_inode->i_attr_flags |= INODE_CHUNKED_ATTR_PRESENT;
	g_op_inode->i_attr_flags &= ~INODE_IS_CHUNKED_DATA_FILE;
	cm_set_inode(cm, g_op_inode);
	cm_set_op(cm, 0, OP_REVOKE_STATEID);
	cm->compound->c_args->argarray.argarray_val[0]
		.nfs_argop4_u.oprevoke_stateid.rsa_stateid =
		make_stateid(0xBE);

	nfs4_op_revoke_stateid(cm->compound);
	ck_assert_int_eq(cm->compound->c_res->resarray.resarray_val[0]
				 .nfs_resop4_u.oprevoke_stateid.rsr_status,
			 NFS4ERR_NOTSUPP);

	g_op_inode->i_attr_flags = saved_flags;
	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* H. BULK_REVOKE_STATEID op handler                                   */
/* ------------------------------------------------------------------ */

/*
 * Bulk-revoking a clientid removes all entries for that client.
 */
START_TEST(test_op_bulk_revoke_stateid_ok)
{
	clientid4 cid = 0xDEAD;
	stateid4 s1 = make_stateid(0xD1);
	stateid4 s2 = make_stateid(0xD2);
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_PNFS_MDS);

	ck_assert_int_eq(trust_stateid_register_fh(
				 &s1, 0, 111, cm->nc->nc_client.c_id, cid,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register_fh(
				 &s2, 0, 222, cm->nc->nc_client.c_id, cid,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 future_expire_ns(), ""),
			 0);

	cm_set_op(cm, 0, OP_BULK_REVOKE_STATEID);

	BULK_REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opbulk_revoke_stateid;
	args->brsa_clientid = cid;

	nfs4_op_bulk_revoke_stateid(cm->compound);

	BULK_REVOKE_STATEID4res *res =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opbulk_revoke_stateid;
	ck_assert_int_eq(res->brsr_status, NFS4_OK);

	ck_assert_ptr_null(trust_stateid_find(&s1));
	ck_assert_ptr_null(trust_stateid_find(&s2));

	cm_free(cm);
}
END_TEST

/*
 * Bulk revoke without MDS flag must fail.
 */
START_TEST(test_op_bulk_revoke_stateid_not_from_mds)
{
	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_op(cm, 0, OP_BULK_REVOKE_STATEID);

	BULK_REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opbulk_revoke_stateid;
	args->brsa_clientid = 0x1111;

	nfs4_op_bulk_revoke_stateid(cm->compound);

	BULK_REVOKE_STATEID4res *res =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opbulk_revoke_stateid;
	ck_assert_int_eq(res->brsr_status, NFS4ERR_PERM);

	cm_free(cm);
}
END_TEST

/*
 * The one that matters most: BULK_REVOKE_STATEID from a plain client
 * would revoke every trust entry belonging to the named client, which
 * stops that client's I/O on this data server outright.  A session that
 * presented only USE_NON_PNFS must not get there.
 */
START_TEST(test_op_bulk_revoke_stateid_plain_client_rejected)
{
	struct cm_ctx *cm = cm_alloc(1, EXCHGID4_FLAG_USE_NON_PNFS);
	stateid4 stid = make_stateid(0xBD);

	ck_assert_int_eq(trust_stateid_register(
				 &stid, g_op_inode->i_ino, 0x3333,
				 CHUNK_GUARD_CLIENT_ID_NONE, LAYOUTIOMODE4_RW,
				 future_expire_ns(), ""),
			 0);

	cm_set_op(cm, 0, OP_BULK_REVOKE_STATEID);

	BULK_REVOKE_STATEID4args *args =
		&cm->compound->c_args->argarray.argarray_val[0]
			 .nfs_argop4_u.opbulk_revoke_stateid;
	args->brsa_clientid = 0x3333;

	nfs4_op_bulk_revoke_stateid(cm->compound);

	BULK_REVOKE_STATEID4res *res =
		&cm->compound->c_res->resarray.resarray_val[0]
			 .nfs_resop4_u.opbulk_revoke_stateid;
	ck_assert_int_eq(res->brsr_status, NFS4ERR_PERM);

	struct trust_entry *te = trust_stateid_find(&stid);

	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);
	trust_stateid_revoke(&stid);

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* I. CHUNK_WRITE trust validation hook                                */
/* ------------------------------------------------------------------ */

/*
 * Build a minimal CHUNK_WRITE compound.  A 512-byte payload of zeros,
 * no CRC32 array, anonymous owner.  The only field under test is the
 * stateid, so the actual write is expected to succeed (or fail for
 * reasons unrelated to trust).
 *
 * We accept NFS4_OK or NFS4ERR_IO as "passed trust validation" --
 * NFS4ERR_IO means the chunk store wasn't initialised (fine for unit
 * tests), but it means the trust check didn't block the write.
 */
#define CHUNK_TEST_SIZE 512

static void chunk_set_write_args(struct cm_ctx *cm, const stateid4 *stid)
{
	static char buf[CHUNK_TEST_SIZE];
	static uint32_t co_ids[1];

	cm_set_op(cm, 0, OP_CHUNK_WRITE);

	CHUNK_WRITE4args *args = &cm->compound->c_args->argarray.argarray_val[0]
					  .nfs_argop4_u.opchunk_write;

	if (stid)
		args->cwa_stateid = *stid;
	/* else: zero-initialised = anonymous stateid */

	args->cwa_offset = 0;
	args->cwa_stable = FILE_SYNC4;
	args->cwa_chunk_size = CHUNK_TEST_SIZE;
	args->cwa_chunks.cwa_chunks_val = buf;
	args->cwa_chunks.cwa_chunks_len = CHUNK_TEST_SIZE;
	/* Avoid reserved client-id sentinels rejected by the DS. */
	args->cwa_cohort_id = 0;
	args->cwa_client_id = 0xBEEF;
	co_ids[0] = 99;
	args->cwa_co_ids.cwa_co_ids_len = 1;
	args->cwa_co_ids.cwa_co_ids_val = co_ids;
	/* no checksum array */
}

/*
 * A stateid registered in the trust table (TRUST_ACTIVE, not expired)
 * must pass the validation hook.
 */
START_TEST(test_chunk_trusted_stateid_allowed)
{
	stateid4 stid = make_stateid(0xE1);

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct cm_ctx *cm = cm_alloc(1, 0); /* CHUNK_WRITE has no MDS check */

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	/* NFS4_OK or NFS4ERR_IO are both acceptable: trust check passed. */
	ck_assert(res->cwr_status == NFS4_OK || res->cwr_status == NFS4ERR_IO);

	/*
	 * Free the three co-indexed per-chunk arrays allocated by
	 * nfs4_op_chunk_write (cwr_block_status, cwr_block_activated,
	 * cwr_owners).
	 */
	CHUNK_WRITE4resok *ok = &res->CHUNK_WRITE4res_u.cwr_resok4;

	free(ok->cwr_block_status.cwr_block_status_val);
	free(ok->cwr_block_activated.cwr_block_activated_val);
	free(ok->cwr_owners.cwr_owners_val);
	ok->cwr_block_status.cwr_block_status_val = NULL;
	ok->cwr_block_activated.cwr_block_activated_val = NULL;
	ok->cwr_owners.cwr_owners_val = NULL;
	ok->cwr_block_status.cwr_block_status_len = 0;
	ok->cwr_block_activated.cwr_block_activated_len = 0;
	ok->cwr_owners.cwr_owners_len = 0;

	cm_free(cm);
}
END_TEST

/*
 * A stateid NOT in the trust table must be rejected with
 * NFS4ERR_BAD_STATEID.  The table is non-empty (we inserted a
 * different entry), so the validation hook is active.
 */
START_TEST(test_chunk_untrusted_stateid_rejected)
{
	/* Insert a dummy entry so the table is non-empty. */
	stateid4 other = make_stateid(0xE2);

	ck_assert_int_eq(trust_stateid_register(
				 &other, 1, 0, CHUNK_GUARD_CLIENT_ID_NONE,
				 LAYOUTIOMODE4_RW, future_expire_ns(), ""),
			 0);

	stateid4 unknown = make_stateid(0xEE); /* not in table */

	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &unknown);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_BAD_STATEID);

	cm_free(cm);
}
END_TEST

/*
 * A stateid whose trust entry has already expired must return
 * NFS4ERR_BAD_STATEID.
 */
START_TEST(test_chunk_expired_stateid_rejected)
{
	stateid4 stid = make_stateid(0xE3);
	uint64_t expired_ns = 1; /* 1 ns after epoch = expired */

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW,
						future_expire_ns(),
						""),
			 0);
	struct trust_entry *te = trust_stateid_find(&stid);

	ck_assert_ptr_nonnull(te);
	/* Reach the read-side expiry state without an invalid registration. */
	atomic_store_explicit(&te->te_expire_ns, expired_ns,
			      memory_order_release);
	trust_entry_put(te);

	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_BAD_STATEID);

	cm_free(cm);
}
END_TEST

/*
 * An entry with TRUST_PENDING must return NFS4ERR_DELAY.
 */
START_TEST(test_chunk_pending_stateid_delay)
{
	stateid4 stid = make_stateid(0xE4);

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	/* Flip TRUST_ACTIVE off, TRUST_PENDING on. */
	struct trust_entry *te = trust_stateid_find(&stid);

	ck_assert_ptr_nonnull(te);
	atomic_fetch_and_explicit(&te->te_flags, ~TRUST_ACTIVE,
				  memory_order_release);
	atomic_fetch_or_explicit(&te->te_flags, TRUST_PENDING,
				 memory_order_release);
	trust_entry_put(te);

	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;
	ck_assert_int_eq(res->cwr_status, NFS4ERR_DELAY);

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Group J: trust_stateid_renewal_scan                                 */
/* ------------------------------------------------------------------ */

/*
 * test_trust_renewal_extends_expire:
 * An entry expiring in 1 second (well below lease_sec/2 = 45s) should
 * have its te_expire_ns extended to approximately now + lease_sec.
 */
START_TEST(test_trust_renewal_extends_expire)
{
	stateid4 stid = make_stateid(0x61);
	uint64_t before = reffs_now_ns();
	/* Expires in 1 second -- below the half-lease threshold of 45s */
	uint64_t soon = before + 1000000000ULL;

	ck_assert_int_eq(trust_stateid_register(&stid, 100, 1,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW, soon, ""),
			 0);

	trust_stateid_renewal_scan(90);

	struct trust_entry *te = trust_stateid_find(&stid);
	ck_assert_ptr_nonnull(te);

	uint64_t exp =
		atomic_load_explicit(&te->te_expire_ns, memory_order_acquire);
	trust_entry_put(te);

	/* Extended: should be roughly before + 90s (allow +/-2s clock jitter) */
	ck_assert_uint_ge(exp, before + 88ULL * 1000000000ULL);

	trust_stateid_revoke(&stid);
}
END_TEST

/*
 * test_trust_renewal_skips_far_future:
 * An entry expiring in 100s is well beyond the 45s renewal threshold
 * (lease_sec=90, threshold=45s).  The expiry must not be changed.
 */
START_TEST(test_trust_renewal_skips_far_future)
{
	stateid4 stid = make_stateid(0x62);
	uint64_t far = reffs_now_ns() + 100ULL * 1000000000ULL;

	ck_assert_int_eq(trust_stateid_register(&stid, 100, 1,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW, far, ""),
			 0);

	trust_stateid_renewal_scan(90); /* threshold = 45s; 100s > 45s */

	struct trust_entry *te = trust_stateid_find(&stid);
	ck_assert_ptr_nonnull(te);

	uint64_t exp =
		atomic_load_explicit(&te->te_expire_ns, memory_order_acquire);
	trust_entry_put(te);

	/*
	 * Expiry must not have been shortened.  Allow 2s of clock drift
	 * between registration and the scan.
	 */
	ck_assert_uint_ge(exp, far - 2ULL * 1000000000ULL);

	trust_stateid_revoke(&stid);
}
END_TEST

/*
 * test_trust_renewal_skips_expired:
 * An entry whose te_expire_ns is in the past (exp <= now) is left for
 * the expiry pass.  The renewal scan must not touch it.
 */
START_TEST(test_trust_renewal_skips_expired)
{
	stateid4 stid = make_stateid(0x63);
	uint64_t past = 1000000000ULL; /* epoch + 1s -- safely in the past */

	ck_assert_int_eq(trust_stateid_register(&stid, 100, 1,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);
	struct trust_entry *te = trust_stateid_find(&stid);

	ck_assert_ptr_nonnull(te);
	atomic_store_explicit(&te->te_expire_ns, past,
			      memory_order_release);
	trust_entry_put(te);

	trust_stateid_renewal_scan(90);

	te = trust_stateid_find(&stid);
	ck_assert_ptr_nonnull(te);

	uint64_t exp =
		atomic_load_explicit(&te->te_expire_ns, memory_order_acquire);
	trust_entry_put(te);

	/* Still the original past value -- renewal does not touch expired entries */
	ck_assert_uint_eq(exp, past);

	trust_stateid_revoke(&stid);
}
END_TEST

/*
 * test_trust_renewal_multiple:
 * Two entries: one near-expiry, one far-future.  Only the near one renews.
 */
START_TEST(test_trust_renewal_multiple)
{
	stateid4 near_stid = make_stateid(0x64);
	stateid4 far_stid = make_stateid(0x65);
	uint64_t now = reffs_now_ns();
	uint64_t soon = now + 1000000000ULL; /* 1s */
	uint64_t far = now + 100ULL * 1000000000ULL; /* 100s */

	ck_assert_int_eq(trust_stateid_register(&near_stid, 100, 1,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW, soon, ""),
			 0);
	ck_assert_int_eq(trust_stateid_register(&far_stid, 101, 2,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW, far, ""),
			 0);

	trust_stateid_renewal_scan(90);

	struct trust_entry *te_near = trust_stateid_find(&near_stid);
	struct trust_entry *te_far = trust_stateid_find(&far_stid);
	ck_assert_ptr_nonnull(te_near);
	ck_assert_ptr_nonnull(te_far);

	uint64_t exp_near = atomic_load_explicit(&te_near->te_expire_ns,
						 memory_order_acquire);
	uint64_t exp_far = atomic_load_explicit(&te_far->te_expire_ns,
						memory_order_acquire);

	trust_entry_put(te_near);
	trust_entry_put(te_far);

	/* Near entry was extended */
	ck_assert_uint_ge(exp_near, now + 88ULL * 1000000000ULL);
	/* Far entry was not changed */
	ck_assert_uint_ge(exp_far, far - 2ULL * 1000000000ULL);

	trust_stateid_revoke(&near_stid);
	trust_stateid_revoke(&far_stid);
}
END_TEST

/*
 * test_trust_renewal_zero_lease:
 * With lease_sec=0 the threshold is 0 and no entry qualifies for
 * renewal (nothing has a positive remaining lifetime that is < 0).
 * Verify the function does not crash.
 */
START_TEST(test_trust_renewal_zero_lease)
{
	stateid4 stid = make_stateid(0x66);
	uint64_t soon = reffs_now_ns() + 1000000000ULL;

	ck_assert_int_eq(trust_stateid_register(&stid, 100, 1,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW, soon, ""),
			 0);

	/* lease_sec=0: threshold=0, new_lifetime=0 -- no renewal */
	trust_stateid_renewal_scan(0);

	struct trust_entry *te = trust_stateid_find(&stid);
	ck_assert_ptr_nonnull(te);

	uint64_t exp =
		atomic_load_explicit(&te->te_expire_ns, memory_order_acquire);
	trust_entry_put(te);

	/* Entry should still expire in ~1s, not be zeroed out */
	ck_assert_uint_gt(exp, reffs_now_ns());

	trust_stateid_revoke(&stid);
}
END_TEST

/*
 * The binding itself: a CHUNK_WRITE whose cg_client_id differs from
 * the writer identity the metadata server registered must be rejected
 * with NFS4ERR_BAD_STATEID.  chunk_set_write_args presents 0xBEEF, so
 * registering anything else is a mismatch.
 *
 * This is the case the draft calls spoofing another writer's identity;
 * without it, any client holding a valid layout stateid could write
 * under a different writer's guard.
 */
START_TEST(test_chunk_client_id_mismatch_rejected)
{
	stateid4 stid = make_stateid(0xE7);

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						0x1234, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;

	ck_assert_int_eq(res->cwr_status, NFS4ERR_BAD_STATEID);

	cm_free(cm);
}
END_TEST

/*
 * The matching case must get through the hook, or the binding would
 * reject the legitimate writer too.
 */
START_TEST(test_chunk_client_id_match_allowed)
{
	stateid4 stid = make_stateid(0xE8);

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						0xBEEF, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;

	ck_assert_int_ne(res->cwr_status, NFS4ERR_BAD_STATEID);

	CHUNK_WRITE4resok *ok = &res->CHUNK_WRITE4res_u.cwr_resok4;

	free(ok->cwr_block_status.cwr_block_status_val);
	free(ok->cwr_block_activated.cwr_block_activated_val);
	free(ok->cwr_owners.cwr_owners_val);
	memset(ok, 0, sizeof(*ok));

	cm_free(cm);
}
END_TEST

/*
 * An entry registered with the reserved NONE records no binding, so
 * any writer identity passes.  This is what keeps a data server
 * working against a metadata server that does not supply
 * tsa_client_id -- combined mode, or a third-party implementation.
 */
START_TEST(test_chunk_client_id_unbound_allows_any)
{
	stateid4 stid = make_stateid(0xE9);

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						CHUNK_GUARD_CLIENT_ID_NONE,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;

	ck_assert_int_ne(res->cwr_status, NFS4ERR_BAD_STATEID);

	CHUNK_WRITE4resok *ok = &res->CHUNK_WRITE4res_u.cwr_resok4;

	free(ok->cwr_block_status.cwr_block_status_val);
	free(ok->cwr_block_activated.cwr_block_activated_val);
	free(ok->cwr_owners.cwr_owners_val);
	memset(ok, 0, sizeof(*ok));

	cm_free(cm);
}
END_TEST

/* ------------------------------------------------------------------ */
/* J. ffv2_writer_id                                                    */
/* ------------------------------------------------------------------ */

/*
 * The writer identity a layout advertises and the metadata server
 * registers.  Both sites derive it from the clientid4 with this one
 * function, so what it must guarantee is that the value is usable as a
 * cg_client_id at all: never either reserved sentinel.
 */
START_TEST(test_writer_id_never_sentinel)
{
	/* Slot 1 is the first the server allocates. */
	ck_assert_uint_ne(ffv2_writer_id(clientid_make(1, 0, 0)),
			  CHUNK_GUARD_CLIENT_ID_NONE);

	/* The top of the slot range must be mapped off the MDS value. */
	ck_assert_uint_ne(
		ffv2_writer_id(clientid_make(CHUNK_GUARD_CLIENT_ID_MDS, 0, 0)),
		CHUNK_GUARD_CLIENT_ID_MDS);
	ck_assert_uint_ne(
		ffv2_writer_id(clientid_make(CHUNK_GUARD_CLIENT_ID_MDS, 0, 0)),
		CHUNK_GUARD_CLIENT_ID_NONE);
}
END_TEST

/*
 * Stable for one client across successive LAYOUTGETs: the identity has
 * to survive from the layout that advertised it to every CHUNK
 * operation issued under it, so it cannot be freshly allocated per
 * layout.
 */
START_TEST(test_writer_id_stable_per_client)
{
	clientid4 clid = clientid_make(7, 3, 42);

	ck_assert_uint_eq(ffv2_writer_id(clid), ffv2_writer_id(clid));
}
END_TEST

/*
 * Distinct per client, or one writer could present another's identity
 * and pass the data server's comparison.
 */
START_TEST(test_writer_id_distinct_per_client)
{
	ck_assert_uint_ne(ffv2_writer_id(clientid_make(7, 0, 0)),
			  ffv2_writer_id(clientid_make(8, 0, 0)));
}
END_TEST

/*
 * The boot sequence and incarnation must not disturb it.  Both change
 * on a server restart while the slot does not, and the identity is
 * scoped to the slot deliberately.
 */
START_TEST(test_writer_id_ignores_boot_and_incarnation)
{
	ck_assert_uint_eq(ffv2_writer_id(clientid_make(9, 0, 0)),
			  ffv2_writer_id(clientid_make(9, 5, 11)));
}
END_TEST

/* ------------------------------------------------------------------ */
/* K. Writer-identity binding (tsa_client_id)                           */
/* ------------------------------------------------------------------ */

/*
 * The identity the metadata server registers is what a CHUNK
 * operation's cg_client_id is compared against, so it has to survive
 * registration intact.
 */
START_TEST(test_register_records_client_id)
{
	stateid4 s = make_stateid(0x51);

	ck_assert_int_eq(trust_stateid_register(&s, 5, 0xCAFE, 0x1234,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_client_id, 0x1234u);
	trust_entry_put(te);
}
END_TEST

/*
 * A layout stateid belongs to one client, so a re-registration cannot
 * legitimately rebind it to a different writer.  The data server rejects
 * the attempted rebind rather than silently retaining the old identity.
 */
START_TEST(test_reregister_does_not_rebind_client_id)
{
	stateid4 s = make_stateid(0x52);

	ck_assert_int_eq(trust_stateid_register(&s, 5, 0xCAFE, 0x1234,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register(&s, 5, 0xCAFE, 0x9999,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 -EINVAL);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_client_id, 0x1234u);
	trust_entry_put(te);
}
END_TEST

/*
 * An entry registered with the reserved NONE carries no binding.  That
 * is what keeps a data server usable against a metadata server that
 * does not supply tsa_client_id -- combined mode before S4a, and any
 * third-party metadata server that has not implemented the field.
 */
START_TEST(test_register_none_client_id_is_no_binding)
{
	stateid4 s = make_stateid(0x53);

	ck_assert_int_eq(trust_stateid_register(
				 &s, 5, 0xCAFE, CHUNK_GUARD_CLIENT_ID_NONE,
				 LAYOUTIOMODE4_RW, future_expire_ns(), ""),
			 0);

	struct trust_entry *te = trust_stateid_find(&s);

	ck_assert_ptr_nonnull(te);
	ck_assert_uint_eq(te->te_client_id, CHUNK_GUARD_CLIENT_ID_NONE);
	trust_entry_put(te);
}
END_TEST

/* ------------------------------------------------------------------ */
/* Suite                                                               */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */
/* Group K: counters                                                   */
/*                                                                     */
/* The counters exist because the trust path is silent on success --   */
/* see trust_stateid.h.  They are only worth having if they are        */
/* correct, so these assert deltas rather than absolutes: the counters */
/* are deliberately not reset by trust_stateid_fini, so a test that    */
/* asserted absolute values would pass or fail depending on which      */
/* tests ran before it.                                                */

static struct trust_stateid_stats stats_snapshot(void)
{
	struct trust_stateid_stats st;

	trust_stateid_get_stats(&st);
	return st;
}

START_TEST(test_stats_register_counts)
{
	struct trust_stateid_stats a = stats_snapshot();
	stateid4 s1 = make_stateid(0x11);
	stateid4 s2 = make_stateid(0x12);

	ck_assert_int_eq(trust_stateid_register(&s1, 1, 0, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register(&s2, 2, 0, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats b = stats_snapshot();

	ck_assert_uint_eq(b.ts_registers - a.ts_registers, 2);
	ck_assert_uint_eq(b.ts_renewals - a.ts_renewals, 0);
	ck_assert_uint_eq(b.ts_entries, 2);
}
END_TEST

START_TEST(test_stats_renewal_counts_separately)
{
	stateid4 s = make_stateid(0x13);

	ck_assert_int_eq(trust_stateid_register(&s, 1, 0, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats a = stats_snapshot();

	/* Same stateid.other: updates in place, does not insert. */
	ck_assert_int_eq(trust_stateid_register(&s, 1, 0, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats b = stats_snapshot();

	ck_assert_uint_eq(b.ts_renewals - a.ts_renewals, 1);
	ck_assert_uint_eq(b.ts_registers - a.ts_registers, 0);
	ck_assert_uint_eq(b.ts_entries, 1);
}
END_TEST

START_TEST(test_stats_revoke_counts)
{
	stateid4 s = make_stateid(0x14);

	ck_assert_int_eq(trust_stateid_register(&s, 1, 0, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats a = stats_snapshot();

	trust_stateid_revoke(&s);

	struct trust_stateid_stats b = stats_snapshot();

	ck_assert_uint_eq(b.ts_revokes - a.ts_revokes, 1);
	ck_assert_uint_eq(b.ts_entries, 0);

	/* Revoking what is not there is idempotent and is not counted. */
	trust_stateid_revoke(&s);

	struct trust_stateid_stats c = stats_snapshot();

	ck_assert_uint_eq(c.ts_revokes - b.ts_revokes, 0);
}
END_TEST

START_TEST(test_stats_bulk_revoke_counts_operations)
{
	stateid4 s1 = make_stateid(0x15);
	stateid4 s2 = make_stateid(0x16);

	ck_assert_int_eq(trust_stateid_register(&s1, 1, 7, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);
	ck_assert_int_eq(trust_stateid_register(&s2, 2, 7, 0, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats a = stats_snapshot();

	trust_stateid_bulk_revoke_scoped(7, 0);

	struct trust_stateid_stats b = stats_snapshot();

	/*
	 * One operation, two entries removed -- the counter is per
	 * operation, so it moves by one and the entry count carries the
	 * rest of the story.
	 */
	ck_assert_uint_eq(b.ts_bulk_revokes - a.ts_bulk_revokes, 1);
	ck_assert_uint_eq(b.ts_entries, 0);
}
END_TEST

START_TEST(test_stats_lookup_hit_and_miss)
{
	stateid4 present = make_stateid(0x17);
	stateid4 absent = make_stateid(0x18);

	ck_assert_int_eq(trust_stateid_register(&present, 1, 0, 0,
						LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats a = stats_snapshot();
	struct trust_entry *te = trust_stateid_find(&present);

	ck_assert_ptr_nonnull(te);
	trust_entry_put(te);

	struct trust_stateid_stats b = stats_snapshot();

	ck_assert_uint_eq(b.ts_lookups - a.ts_lookups, 1);
	ck_assert_uint_eq(b.ts_lookup_misses - a.ts_lookup_misses, 0);

	ck_assert_ptr_null(trust_stateid_find(&absent));

	struct trust_stateid_stats c = stats_snapshot();

	ck_assert_uint_eq(c.ts_lookups - b.ts_lookups, 1);
	ck_assert_uint_eq(c.ts_lookup_misses - b.ts_lookup_misses, 1);
}
END_TEST

START_TEST(test_stats_validation_buckets_are_independent)
{
	/*
	 * Each outcome must land in its own slot.  An off-by-one or a
	 * copy-paste in the seven-way array would otherwise be invisible
	 * -- the totals would still look plausible.
	 */
	static const enum trust_validation_outcome all[] = {
		TRUST_VALIDATE_SPECIAL,	 TRUST_VALIDATE_OK,
		TRUST_VALIDATE_NO_ENTRY, TRUST_VALIDATE_EXPIRED,
		TRUST_VALIDATE_PENDING,	 TRUST_VALIDATE_IOMODE,
		TRUST_VALIDATE_IDENTITY,
	};

	for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		struct trust_stateid_stats a = stats_snapshot();

		trust_stateid_count_validation(all[i]);

		struct trust_stateid_stats b = stats_snapshot();

		for (unsigned j = 0; j < TRUST_VALIDATE_MAX; j++) {
			uint64_t delta = b.ts_validate[j] - a.ts_validate[j];

			ck_assert_uint_eq(delta,
					  (j == (unsigned)all[i]) ? 1 : 0);
		}
	}
}
END_TEST

START_TEST(test_stats_validation_out_of_range_ignored)
{
	struct trust_stateid_stats a = stats_snapshot();

	trust_stateid_count_validation(TRUST_VALIDATE_MAX);
	trust_stateid_count_validation((enum trust_validation_outcome)999);

	struct trust_stateid_stats b = stats_snapshot();

	for (unsigned j = 0; j < TRUST_VALIDATE_MAX; j++)
		ck_assert_uint_eq(b.ts_validate[j] - a.ts_validate[j], 0);
}
END_TEST

START_TEST(test_stats_chunk_write_counts_accept)
{
	stateid4 stid = make_stateid(0x19);

	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						0xBEEF, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats a = stats_snapshot();
	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;

	ck_assert_int_ne(res->cwr_status, NFS4ERR_BAD_STATEID);

	CHUNK_WRITE4resok *ok = &res->CHUNK_WRITE4res_u.cwr_resok4;

	free(ok->cwr_block_status.cwr_block_status_val);
	free(ok->cwr_block_activated.cwr_block_activated_val);
	free(ok->cwr_owners.cwr_owners_val);
	memset(ok, 0, sizeof(*ok));
	cm_free(cm);

	struct trust_stateid_stats b = stats_snapshot();

	ck_assert_uint_eq(b.ts_validate[TRUST_VALIDATE_OK] -
				  a.ts_validate[TRUST_VALIDATE_OK],
			  1);
}
END_TEST

START_TEST(test_stats_chunk_write_counts_identity_mismatch)
{
	stateid4 stid = make_stateid(0x1A);

	/*
	 * Registered to writer 0x1234; chunk_set_write_args presents
	 * 0xBEEF, so the binding check must reject.
	 */
	ck_assert_int_eq(trust_stateid_register(&stid, g_op_inode->i_ino, 0,
						0x1234, LAYOUTIOMODE4_RW,
						future_expire_ns(), ""),
			 0);

	struct trust_stateid_stats a = stats_snapshot();
	struct cm_ctx *cm = cm_alloc(1, 0);

	cm_set_inode(cm, g_op_inode);
	chunk_set_write_args(cm, &stid);

	nfs4_op_chunk_write(cm->compound);

	CHUNK_WRITE4res *res = &cm->compound->c_res->resarray.resarray_val[0]
					.nfs_resop4_u.opchunk_write;

	ck_assert_int_eq(res->cwr_status, NFS4ERR_BAD_STATEID);
	cm_free(cm);

	struct trust_stateid_stats b = stats_snapshot();

	ck_assert_uint_eq(b.ts_validate[TRUST_VALIDATE_IDENTITY] -
				  a.ts_validate[TRUST_VALIDATE_IDENTITY],
			  1);
	ck_assert_uint_eq(b.ts_validate[TRUST_VALIDATE_OK] -
				  a.ts_validate[TRUST_VALIDATE_OK],
			  0);
}
END_TEST

static Suite *trust_stateid_suite(void)
{
	Suite *s = suite_create("trust_stateid");

	TCase *tc_init = tcase_create("init_fini");
	tcase_add_checked_fixture(tc_init, setup, teardown);
	tcase_add_test(tc_init, test_init_fini_idempotent);
	tcase_add_test(tc_init, test_find_before_init);
	suite_add_tcase(s, tc_init);

	TCase *tc_wid = tcase_create("writer_id");
	tcase_add_test(tc_wid, test_writer_id_never_sentinel);
	tcase_add_test(tc_wid, test_writer_id_stable_per_client);
	tcase_add_test(tc_wid, test_writer_id_distinct_per_client);
	tcase_add_test(tc_wid, test_writer_id_ignores_boot_and_incarnation);
	suite_add_tcase(s, tc_wid);

	TCase *tc_register = tcase_create("register");
	tcase_add_checked_fixture(tc_register, setup, teardown);
	tcase_add_test(tc_register, test_register_basic);
	tcase_add_test(tc_register, test_register_idempotent);
	tcase_add_test(tc_register, test_register_rejects_changed_grant);
	tcase_add_test(tc_register,
		       test_legacy_and_bound_shards_keep_separate_identity);
	tcase_add_test(tc_register, test_register_keeps_later_deadline);
	tcase_add_test(tc_register, test_register_refuses_expired_deadlines);
	tcase_add_test(tc_register, test_register_with_principal);
	tcase_add_test(tc_register, test_register_principal_bound);
	tcase_add_test(tc_register, test_register_two_entries);
	tcase_add_test(tc_register,
		       test_register_same_stateid_for_multiple_shards);
	suite_add_tcase(s, tc_register);

	TCase *tc_bind = tcase_create("client_id_binding");
	tcase_add_checked_fixture(tc_bind, setup, teardown);
	tcase_add_test(tc_bind, test_register_records_client_id);
	tcase_add_test(tc_bind, test_reregister_does_not_rebind_client_id);
	tcase_add_test(tc_bind, test_register_none_client_id_is_no_binding);
	suite_add_tcase(s, tc_bind);

	TCase *tc_find = tcase_create("find");
	tcase_add_checked_fixture(tc_find, setup, teardown);
	tcase_add_test(tc_find, test_find_not_found);
	tcase_add_test(tc_find, test_find_refcount);
	tcase_add_test(tc_find, test_put_null);
	tcase_add_test(tc_find, test_flags_active_after_register);
	suite_add_tcase(s, tc_find);

	TCase *tc_revoke = tcase_create("revoke");
	tcase_add_checked_fixture(tc_revoke, setup, teardown);
	tcase_add_test(tc_revoke, test_revoke_removes_entry);
	tcase_add_test(tc_revoke, test_revoke_not_found);
	tcase_add_test(tc_revoke, test_revoke_then_reregister);
	tcase_add_test(tc_revoke, test_bulk_revoke_by_clientid);
	tcase_add_test(tc_revoke, test_bulk_revoke_all);
	tcase_add_test(tc_revoke, test_bulk_revoke_empty);
	tcase_add_test(tc_revoke, test_bulk_revoke_scoped_issuer_and_target);
	tcase_add_test(tc_revoke, test_bulk_revoke_scoped_zero_target);
	suite_add_tcase(s, tc_revoke);

	TCase *tc_expire = tcase_create("convert_expire");
	tcase_add_test(tc_expire, test_convert_expire_future);
	tcase_add_test(tc_expire, test_convert_expire_past);
	tcase_add_test(tc_expire, test_convert_expire_invalid_nsec);
	tcase_add_test(tc_expire, test_convert_expire_no_overflow);
	suite_add_tcase(s, tc_expire);

	TCase *tc_f = tcase_create("op_trust_stateid");
	tcase_add_checked_fixture(tc_f, op_setup, op_teardown);
	tcase_add_test(tc_f, test_op_trust_stateid_ok);
	tcase_add_test(tc_f, test_op_trust_stateid_mode_change_is_inval);
	tcase_add_test(tc_f, test_op_trust_stateid_principal_uses_wire_length);
	tcase_add_test(tc_f, test_op_trust_stateid_not_from_mds);
	tcase_add_test(tc_f, test_op_trust_stateid_plain_client_rejected);
	tcase_add_test(tc_f, test_op_trust_stateid_anon_rejected);
	tcase_add_test(tc_f, test_op_trust_stateid_no_fh);
	tcase_add_test(tc_f, test_op_trust_stateid_past_expire);
	tcase_add_test(tc_f, test_op_trust_stateid_principal_on_auth_sys);
	suite_add_tcase(s, tc_f);

	TCase *tc_g = tcase_create("op_revoke_stateid");
	tcase_add_checked_fixture(tc_g, op_setup, op_teardown);
	tcase_add_test(tc_g, test_op_revoke_stateid_ok);
	tcase_add_test(tc_g, test_op_revoke_stateid_wrong_issuer_is_noop);
	tcase_add_test(tc_g, test_op_revoke_stateid_not_from_mds);
	tcase_add_test(tc_g, test_op_revoke_stateid_plain_client_rejected);
	tcase_add_test(tc_g, test_op_revoke_stateid_special_stateid);
	tcase_add_test(tc_g,
		       test_op_revoke_stateid_nonanonymous_special_stateid);
	tcase_add_test(tc_g, test_op_revoke_stateid_directory_rejected);
	tcase_add_test(tc_g, test_op_revoke_stateid_nonchunked_rejected);
	tcase_add_test(tc_g, test_op_revoke_stateid_no_fh);
	suite_add_tcase(s, tc_g);

	TCase *tc_h = tcase_create("op_bulk_revoke_stateid");
	tcase_add_checked_fixture(tc_h, op_setup, op_teardown);
	tcase_add_test(tc_h, test_op_bulk_revoke_stateid_ok);
	tcase_add_test(tc_h, test_op_bulk_revoke_stateid_not_from_mds);
	tcase_add_test(tc_h, test_op_bulk_revoke_stateid_plain_client_rejected);
	suite_add_tcase(s, tc_h);

	TCase *tc_i = tcase_create("chunk_trust_hook");
	tcase_add_checked_fixture(tc_i, op_setup, op_teardown);
	tcase_add_test(tc_i, test_chunk_trusted_stateid_allowed);
	tcase_add_test(tc_i, test_chunk_untrusted_stateid_rejected);
	tcase_add_test(tc_i, test_chunk_expired_stateid_rejected);
	tcase_add_test(tc_i, test_chunk_pending_stateid_delay);
	tcase_add_test(tc_i, test_chunk_client_id_mismatch_rejected);
	tcase_add_test(tc_i, test_chunk_client_id_match_allowed);
	tcase_add_test(tc_i, test_chunk_client_id_unbound_allows_any);
	suite_add_tcase(s, tc_i);

	TCase *tc_j = tcase_create("renewal");
	tcase_add_checked_fixture(tc_j, setup, teardown);
	tcase_add_test(tc_j, test_trust_renewal_extends_expire);
	tcase_add_test(tc_j, test_trust_renewal_skips_far_future);
	tcase_add_test(tc_j, test_trust_renewal_skips_expired);
	tcase_add_test(tc_j, test_trust_renewal_multiple);
	tcase_add_test(tc_j, test_trust_renewal_zero_lease);
	suite_add_tcase(s, tc_j);

	TCase *tc_k = tcase_create("counters");
	tcase_add_checked_fixture(tc_k, setup, teardown);
	tcase_add_test(tc_k, test_stats_register_counts);
	tcase_add_test(tc_k, test_stats_renewal_counts_separately);
	tcase_add_test(tc_k, test_stats_revoke_counts);
	tcase_add_test(tc_k, test_stats_bulk_revoke_counts_operations);
	tcase_add_test(tc_k, test_stats_lookup_hit_and_miss);
	tcase_add_test(tc_k, test_stats_validation_buckets_are_independent);
	tcase_add_test(tc_k, test_stats_validation_out_of_range_ignored);
	suite_add_tcase(s, tc_k);

	TCase *tc_l = tcase_create("counters_chunk");
	tcase_add_checked_fixture(tc_l, op_setup, op_teardown);
	tcase_add_test(tc_l, test_stats_chunk_write_counts_accept);
	tcase_add_test(tc_l, test_stats_chunk_write_counts_identity_mismatch);
	suite_add_tcase(s, tc_l);

	return s;
}

int main(void)
{
	return reffs_test_run_suite(trust_stateid_suite(), NULL, NULL);
}
