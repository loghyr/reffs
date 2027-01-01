/*
 * SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com>
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

#include <urcu/compiler.h>
#include <urcu/rculfhash.h>

#include "nfsv42_xdr.h"
#include "reffs/log.h"
#include "reffs/rcu.h"
#include "reffs/client.h"
#include "reffs/client_persist.h"
#include "reffs/server.h"
#include "nfs4/trace/nfs4.h"
#include "reffs/time.h"
#include "nfs4/stateid.h"
#include "nfs4/client.h"

/* ------------------------------------------------------------------ */
/* RCU / release callbacks                                             */

static void nfs4_client_free_rcu(struct rcu_head *rcu)
{
	struct client *client = caa_container_of(rcu, struct client, c_rcu);
	struct nfs4_client *nc = client_to_nfs4(client);
	struct nfs4_lock_owner *lo, *tmp;
	struct nfs4_dev_notify *dn, *dn_tmp;

	cds_list_for_each_entry_safe(lo, tmp, &nc->nc_lock_owners,
				     lo_base.lo_list) {
		cds_list_del(&lo->lo_base.lo_list);
		lock_owner_put(&lo->lo_base); /* drop list ref */
	}

	pthread_mutex_destroy(&nc->nc_exchange_mutex);
	pthread_mutex_destroy(&nc->nc_lock_owners_mutex);

	cds_list_for_each_entry_safe(dn, dn_tmp, &nc->nc_dev_notify, dn_list) {
		cds_list_del(&dn->dn_list);
		free(dn);
	}

	pthread_mutex_destroy(&nc->nc_dev_notify_mutex);

	free(nc->nc_create_reply);

	if (client->c_stateids)
		cds_lfht_destroy(client->c_stateids, NULL);

	free(nc);
}

static void nfs4_client_release(struct urcu_ref *ref)
{
	struct client *client = caa_container_of(ref, struct client, c_ref);

	call_rcu(&client->c_rcu, nfs4_client_free_rcu);
}

struct nfs4_client *nfs4_client_get(struct nfs4_client *nc)
{
	if (!nc)
		return NULL;

	return client_get(&nc->nc_client) ? nc : NULL;
}

void nfs4_client_put(struct nfs4_client *nc)
{
	if (nc)
		client_put(&nc->nc_client);
}

/*
 * nfs4_client_find_other_registered_ps -- iterate the client hashtable
 * for the first in-memory client (other than `self`) holding the
 * registered-PS privilege with a matching GSS principal.
 *
 * Used by the squat guard: a second PROXY_REGISTRATION
 * from a different session (different clientid) but the same
 * principal is either a renewal (same prr_registration_id) or a
 * squat (different id).  The handler decides which based on the
 * returned client's nc_ps_registration_id.
 *
 * Rule 6 lifecycle: takes a find ref via urcu_ref_get_unless_zero
 * and skips dying entries.  Caller drops the ref via
 * nfs4_client_put().  rcu_read_lock is held only across the scan.
 *
 * Returns ref-bumped match or NULL.  Lease expiry is NOT consulted
 * here -- the caller distinguishes valid-lease-squat from
 * expired-treat-as-fresh.
 */
struct nfs4_client *nfs4_client_find_other_registered_ps(
	struct server_state *ss, const struct nfs4_client *self,
	const char *principal, const char *tls_fingerprint)
{
	struct cds_lfht_iter iter;
	struct cds_lfht_node *node;
	struct nfs4_client *match = NULL;
	bool have_principal = principal && principal[0] != '\0';
	bool have_fingerprint = tls_fingerprint && tls_fingerprint[0] != '\0';

	if (!ss || !ss->ss_client_ht || (!have_principal && !have_fingerprint))
		return NULL;

	rcu_read_lock();
	cds_lfht_first(ss->ss_client_ht, &iter);
	while ((node = cds_lfht_iter_get_node(&iter)) != NULL) {
		struct client *c =
			caa_container_of(node, struct client, c_node);
		struct nfs4_client *nc = client_to_nfs4(c);

		cds_lfht_next(ss->ss_client_ht, &iter);

		if (nc == self)
			continue;
		/*
		 * Acquire-load pairs with the release-store in
		 * proxy_registration.c that publishes nc_is_registered_ps:
		 * if we observe true here, the adjacent nc_ps_principal /
		 * nc_ps_tls_fingerprint / nc_ps_registration_id /
		 * nc_ps_lease_expire_ns fields are also visible.
		 */
		if (!atomic_load_explicit(&nc->nc_is_registered_ps,
					  memory_order_acquire))
			continue;

		bool matches = false;

		if (have_principal && nc->nc_ps_principal[0] != '\0' &&
		    strcmp(nc->nc_ps_principal, principal) == 0)
			matches = true;
		if (!matches && have_fingerprint &&
		    nc->nc_ps_tls_fingerprint[0] != '\0' &&
		    strcmp(nc->nc_ps_tls_fingerprint, tls_fingerprint) == 0)
			matches = true;
		if (!matches)
			continue;
		if (!client_get(c))
			continue; /* dying */
		match = nc;
		break;
	}
	rcu_read_unlock();
	return match;
}

/* ------------------------------------------------------------------ */
/* Alloc                                                               */

struct nfs4_client *nfs4_client_alloc(const verifier4 *verifier,
				      const struct sockaddr_in *sin,
				      uint16_t incarnation,
				      clientid4 assigned_id,
				      uid_t principal_uid)
{
	struct nfs4_client *nc;
	int ret;

	nc = calloc(1, sizeof(*nc));
	if (!nc)
		return NULL;

	memcpy(&nc->nc_verifier, verifier, sizeof(*verifier));
	memcpy(&nc->nc_sin, sin, sizeof(*sin));
	nc->nc_incarnation = incarnation;
	nc->nc_confirmed = false;
	nc->nc_principal_uid = principal_uid;
	__atomic_store_n(&nc->nc_last_renew_ns, reffs_now_ns(),
			 __ATOMIC_RELAXED);

	pthread_mutex_init(&nc->nc_exchange_mutex, NULL);
	CDS_INIT_LIST_HEAD(&nc->nc_lock_owners);
	pthread_mutex_init(&nc->nc_lock_owners_mutex, NULL);
	CDS_INIT_LIST_HEAD(&nc->nc_dev_notify);
	pthread_mutex_init(&nc->nc_dev_notify_mutex, NULL);

	ret = client_assign(&nc->nc_client, (uint64_t)assigned_id,
			    nfs4_client_free_rcu, nfs4_client_release);
	if (ret) {
		pthread_mutex_destroy(&nc->nc_exchange_mutex);
		pthread_mutex_destroy(&nc->nc_lock_owners_mutex);
		pthread_mutex_destroy(&nc->nc_dev_notify_mutex);
		free(nc);
		return NULL;
	}

	nc->nc_client.c_layout_errors = &nc->nc_layout_errors;

	return nc;
}

/* ------------------------------------------------------------------ */
/* Find by clientid4                                                   */

struct nfs4_client *nfs4_client_find(clientid4 clid)
{
	struct client *client = client_find((uint64_t)clid);

	if (!client)
		return NULL;

	return client_to_nfs4(client);
}

/* ------------------------------------------------------------------ */
/* Find by owner (EXCHANGE_ID path -- disk IO acceptable)              */

struct find_owner_cb_arg {
	const client_owner4 *owner;
	uint32_t slot; /* UINT32_MAX until matched */
};

static int find_owner_cb(const struct client_identity_record *cir, void *arg)
{
	struct find_owner_cb_arg *a = arg;

	if (cir->cir_ownerid_len != a->owner->co_ownerid.co_ownerid_len)
		return 0;
	if (memcmp(cir->cir_ownerid, a->owner->co_ownerid.co_ownerid_val,
		   cir->cir_ownerid_len) != 0)
		return 0;

	a->slot = cir->cir_slot;
	return 1; /* stop iteration */
}

struct nfs4_client *nfs4_client_find_by_owner(struct server_state *ss,
					      uint16_t boot_seq,
					      const client_owner4 *owner,
					      uint32_t *out_slot)
{
	struct find_owner_cb_arg cb_arg;
	struct client_incarnation_record incs[CLIENT_INCARNATION_MAX];
	size_t nincs = 0;
	int ret;
	struct nfs4_client *nc = NULL;

	if (out_slot)
		*out_slot = UINT32_MAX;

	cb_arg.owner = owner;
	cb_arg.slot = UINT32_MAX;

	ret = ss->ss_persist_ops->client_identity_load(ss->ss_persist_ctx,
						       find_owner_cb, &cb_arg);
	if (ret < 0)
		return NULL;
	if (cb_arg.slot == UINT32_MAX)
		return NULL;

	if (out_slot)
		*out_slot = cb_arg.slot;

	ret = ss->ss_persist_ops->client_incarnation_load(
		ss->ss_persist_ctx, incs, CLIENT_INCARNATION_MAX, &nincs);
	if (ret < 0)
		return NULL;

	for (size_t i = 0; i < nincs; i++) {
		if (incs[i].crc_slot != cb_arg.slot)
			continue;

		clientid4 clid = clientid_make(
			cb_arg.slot, incs[i].crc_incarnation, boot_seq);
		nc = nfs4_client_find(clid);
		break;
	}

	return nc;
}

/* ------------------------------------------------------------------ */
/* Device-notification subscriptions (RFC 8881 sec 18.40)              */

int nfs4_client_dev_notify_set(struct nfs4_client *nc, layouttype4 layout_type,
			       uint32_t dstore_id, uint32_t mask)
{
	struct nfs4_dev_notify *dn;

	pthread_mutex_lock(&nc->nc_dev_notify_mutex);
	cds_list_for_each_entry(dn, &nc->nc_dev_notify, dn_list) {
		if (dn->dn_layout_type != layout_type ||
		    dn->dn_dstore_id != dstore_id)
			continue;
		if (mask)
			dn->dn_mask = mask; /* last bitmap wins */
		else {
			cds_list_del(&dn->dn_list); /* empty turns off */
			free(dn);
		}
		pthread_mutex_unlock(&nc->nc_dev_notify_mutex);
		return 0;
	}
	if (mask) {
		dn = calloc(1, sizeof(*dn));
		if (!dn) {
			pthread_mutex_unlock(&nc->nc_dev_notify_mutex);
			return -ENOMEM;
		}
		dn->dn_layout_type = layout_type;
		dn->dn_dstore_id = dstore_id;
		dn->dn_mask = mask;
		cds_list_add(&dn->dn_list, &nc->nc_dev_notify);
	}
	pthread_mutex_unlock(&nc->nc_dev_notify_mutex);
	return 0;
}

unsigned int nfs4_client_dev_notify_collect(struct nfs4_client *nc,
					    layouttype4 layout_type,
					    uint32_t type_bit, uint32_t *ids,
					    unsigned int max)
{
	struct nfs4_dev_notify *dn;
	unsigned int n = 0;

	pthread_mutex_lock(&nc->nc_dev_notify_mutex);
	cds_list_for_each_entry(dn, &nc->nc_dev_notify, dn_list) {
		if (n >= max)
			break;
		if (dn->dn_layout_type == layout_type &&
		    (dn->dn_mask & type_bit))
			ids[n++] = dn->dn_dstore_id;
	}
	pthread_mutex_unlock(&nc->nc_dev_notify_mutex);
	return n;
}

uint32_t nfs4_client_dev_notify_mask(struct nfs4_client *nc,
				     layouttype4 layout_type,
				     uint32_t dstore_id)
{
	struct nfs4_dev_notify *dn;
	uint32_t mask = 0;

	pthread_mutex_lock(&nc->nc_dev_notify_mutex);
	cds_list_for_each_entry(dn, &nc->nc_dev_notify, dn_list) {
		if (dn->dn_layout_type == layout_type &&
		    dn->dn_dstore_id == dstore_id) {
			mask = dn->dn_mask;
			break;
		}
	}
	pthread_mutex_unlock(&nc->nc_dev_notify_mutex);
	return mask;
}
