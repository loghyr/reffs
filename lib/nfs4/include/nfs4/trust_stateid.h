/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

/*
 * DS trust table -- flexfiles v2 tight coupling.
 *
 * The MDS registers layout stateids in this table via TRUST_STATEID.
 * CHUNK_WRITE and CHUNK_READ validate the client's stateid against the
 * table before allowing I/O.
 *
 * The table is a global cds_lfht hashed by the 12-byte stateid.other
 * field.  A layout stateid may cover several shard filehandles on one
 * data server, so protocol lookups also match the registering
 * superblock/inode pair.  Rule 6 (ref-counting.md) governs the entry
 * lifecycle.
 *
 * Flags (te_flags):
 *   TRUST_ACTIVE   -- stateid is fully registered, I/O allowed
 *   TRUST_PENDING  -- MDS re-registered after crash; DS returns
 *                     NFS4ERR_DELAY until the MDS confirms (see
 *                     BULK_REVOKE then re-register flow)
 */

#ifndef _REFFS_NFS4_TRUST_STATEID_H
#define _REFFS_NFS4_TRUST_STATEID_H

#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>

#include <urcu/rculfhash.h>
#include <urcu/ref.h>
#include <urcu/rculist.h>

#include "nfsv42_xdr.h"

/* Maximum length of the principal string stored in a trust entry. */
#define TRUST_PRINCIPAL_MAX 256

/* te_flags bits */
#define TRUST_ACTIVE (1u << 0) /* stateid accepted for I/O */
#define TRUST_PENDING (1u << 1) /* pending revalidation (MDS reboot) */

struct trust_entry {
	struct cds_lfht_node te_ht_node; /* MUST be first */
	struct rcu_head te_rcu; /* for call_rcu */
	struct urcu_ref te_ref;

	uint8_t te_other[NFS4_OTHER_SIZE]; /* stateid.other -- hash key */
	uint64_t te_sb; /* immutable superblock from registration */
	uint64_t te_ino; /* inode (from current FH) */
	clientid4 te_issuer_clientid; /* metadata server control session */
	clientid4 te_target_clientid; /* pNFS client whose layout is trusted */
	layoutiomode4 te_iomode; /* immutable READ or RW grant mode */

	/*
	 * Expiry in CLOCK_MONOTONIC nanoseconds.
	 * _Atomic so the lease-reaper can renew without locking.
	 */
	_Atomic uint64_t te_expire_ns;

	_Atomic uint32_t te_flags; /* TRUST_ACTIVE | TRUST_PENDING */

	/*
	 * Principal string from tsa_principal (UTF-8).  Written once at
	 * registration time; read-only thereafter.  Empty string = no
	 * principal constraint (AUTH_SYS from a trusted MDS).
	 */
	char te_principal[TRUST_PRINCIPAL_MAX];

	/*
	 * The writer identity the metadata server registered for this
	 * layout (tsa_client_id).  A CHUNK operation that presents a
	 * cg_client_id must match it; see chunk.c.
	 *
	 * Write-once at registration, like te_principal: a layout
	 * stateid belongs to one client, so a re-registration cannot
	 * legitimately change the binding, and leaving it immutable
	 * keeps it readable without atomics while the entry is live.
	 *
	 * CHUNK_GUARD_CLIENT_ID_NONE means the metadata server recorded
	 * no binding.
	 */
	uint32_t te_client_id;
};

/* ------------------------------------------------------------------ */
/* Observability                                                       */

/*
 * Outcome of validating one presented layout stateid against the
 * table.  Every consumer that gates I/O on a trust entry reports one
 * of these, so the counters describe the whole tight-coupling path
 * rather than a single caller's portion of it.
 *
 * These exist because the path is otherwise invisible.  Nothing on
 * the success side of registration or validation is traced, so a
 * working tight-coupled deployment and one where the client silently
 * fell back to the anonymous stateid produce identical logs.  On
 * 2026-08-06 that cost a wrong conclusion -- a passing run was read
 * as proof the chain was dead, on a grep that could not have matched
 * either way.  A counter answers the question a trace cannot.
 */
enum trust_validation_outcome {
	TRUST_VALIDATE_SPECIAL = 0, /* special stateid; check bypassed */
	TRUST_VALIDATE_OK, /* real stateid, accepted */
	TRUST_VALIDATE_NO_ENTRY, /* no trust entry -- BAD_STATEID */
	TRUST_VALIDATE_EXPIRED, /* entry past te_expire_ns */
	TRUST_VALIDATE_PENDING, /* TRUST_PENDING -- DELAY */
	TRUST_VALIDATE_IOMODE, /* read-only entry, write asked */
	TRUST_VALIDATE_IDENTITY, /* writer identity mismatch */
	TRUST_VALIDATE_MAX
};

/*
 * Snapshot of the table's counters.  All monotonic since startup
 * except ts_entries, which is the live entry count at snapshot time.
 */
struct trust_stateid_stats {
	uint64_t ts_registers; /* new entries inserted */
	uint64_t ts_renewals; /* re-registration of a live entry */
	uint64_t ts_revokes; /* REVOKE_STATEID that found an entry */
	uint64_t ts_bulk_revokes; /* BULK_REVOKE_STATEID operations */
	uint64_t ts_expired; /* entries reaped on expiry */
	uint64_t ts_lookups; /* trust_stateid_find calls */
	uint64_t ts_lookup_misses; /* of those, returning NULL */
	uint64_t ts_validate[TRUST_VALIDATE_MAX];
	uint64_t ts_entries; /* live entries, counted at snapshot */
};

/*
 * trust_stateid_count_validation -- record one validation outcome.
 *
 * Called by every gate that consumes a trust entry (the CHUNK family
 * in chunk.c, the proxy short-circuit in ps_shortcircuit.c) so the
 * counters stay complete as consumers are added.
 */
void trust_stateid_count_validation(enum trust_validation_outcome outcome);

/*
 * trust_stateid_get_stats -- fill *out with a counter snapshot.
 *
 * The counters are read with relaxed ordering and the live entry
 * count is a lazy walk, so the snapshot is not a consistent
 * cross-section of a running server.  That is deliberate: this is a
 * diagnostic surface, and making it consistent would mean locking the
 * table against the I/O path it exists to measure.
 */
void trust_stateid_get_stats(struct trust_stateid_stats *out);

/* ------------------------------------------------------------------ */
/* Lifecycle                                                           */

/*
 * trust_stateid_init -- allocate the global hash table and start the
 * expiry reaper thread.  Called at server startup.
 */
int trust_stateid_init(void);

/*
 * trust_stateid_fini -- drain the hash table, stop the reaper, and
 * free all resources.  Called at server shutdown.
 */
void trust_stateid_fini(void);

/* ------------------------------------------------------------------ */
/* Mutation                                                            */

/*
 * trust_stateid_register -- legacy insert/update helper for tests.
 *
 * If an entry for the same stateid.other and filehandle already exists,
 * an exact registration may extend its expiry and refresh flags. Immutable
 * grant fields, including the zero legacy superblock, cannot change.
 * Another filehandle gets its own entry.
 *
 * The helper records target clientid4 zero; protocol paths must use
 * trust_stateid_register_fh() so issuer and target identities are both
 * persisted.
 *
 * ino: inode number from compound->c_inode at TRUST_STATEID time.
 * expire_mono_ns: absolute CLOCK_MONOTONIC expiry in nanoseconds.
 * principal: UTF-8 caller principal (empty string for AUTH_SYS MDS).
 *
 * Returns 0 on success, -ENOMEM on allocation failure.
 */
int trust_stateid_register(const stateid4 *stateid, uint64_t ino,
			   clientid4 clientid, uint32_t client_id,
			   layoutiomode4 iomode, uint64_t expire_mono_ns,
			   const char *principal);

/* Register with the complete filehandle identity. */
int trust_stateid_register_fh(const stateid4 *stateid, uint64_t sb,
			      uint64_t ino, clientid4 issuer_clientid,
			      clientid4 target_clientid, uint32_t client_id,
			      layoutiomode4 iomode, uint64_t expire_mono_ns,
			      const char *principal);

/*
 * trust_stateid_revoke -- remove the entry for this stateid.other.
 * No-op if not found.
 */
void trust_stateid_revoke(const stateid4 *stateid);

/* Revoke only when issuer and complete filehandle identity match. */
void trust_stateid_revoke_fh(const stateid4 *stateid, uint64_t sb, uint64_t ino,
			     clientid4 issuer);

/*
 * trust_stateid_bulk_revoke_scoped -- remove entries registered by issuer
 * for target.  A zero target means all targets owned by issuer.
 */
void trust_stateid_bulk_revoke_scoped(clientid4 issuer, clientid4 target);

/* ------------------------------------------------------------------ */
/* Lookup                                                              */

/*
 * trust_stateid_find -- return a ref-bumped trust_entry for stateid,
 * or NULL if not found.
 *
 * The caller must call trust_entry_put() when done.
 * Expired entries ARE returned; the caller must check te_expire_ns.
 */
struct trust_entry *trust_stateid_find(const stateid4 *stateid);

/* Find the registration for a stateid and current shard filehandle. */
struct trust_entry *trust_stateid_find_fh(const stateid4 *stateid, uint64_t sb,
					  uint64_t ino);

/*
 * trust_entry_put -- drop a reference to a trust entry.
 * If the refcount reaches zero the entry is freed via RCU.
 */
void trust_entry_put(struct trust_entry *te);

/* ------------------------------------------------------------------ */
/* Helpers                                                             */

/*
 * trust_stateid_renewal_scan -- extend entries nearing expiry.
 *
 * Called from the trust reaper thread and from unit tests.  Iterates
 * over all entries in the table; any entry whose remaining lifetime is
 * less than lease_sec / 2 gets its te_expire_ns extended by lease_sec.
 * Entries that are already expired (exp <= now) are left for the
 * expiry pass -- this function only extends still-valid entries.
 *
 * No client-liveness check is performed: the lease reaper handles
 * bulk_revoke when a client expires, which removes the entries.  The
 * window between client expiry and bulk_revoke is at most one scan
 * interval; a briefly stale entry that gets one extra renewal is
 * harmless.
 */
void trust_stateid_renewal_scan(uint32_t lease_sec);

/*
 * trust_stateid_convert_expire -- convert a wire nfstime4 expiry
 * (wall clock) to an absolute CLOCK_MONOTONIC nanosecond value.
 *
 * The caller passes the current wall-clock and monotonic readings
 * (taken together) so the conversion is accurate even if clocks drift
 * between the reading and this call.
 *
 * Returns the monotonic deadline, or 0 on invalid/overflow input.
 */
uint64_t trust_stateid_convert_expire(const nfstime4 *expire,
				      uint64_t now_wall_ns,
				      uint64_t now_mono_ns);

#endif /* _REFFS_NFS4_TRUST_STATEID_H */
