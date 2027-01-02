/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "reffs/v1_policy_transition.h"

#define V1_RULES_MAX_LEN    \
	(sizeof(uint32_t) + \
	 SB_MAX_CLIENT_RULES * sizeof(struct sb_registry_client_rule))

static bool nonzero(const uint8_t *bytes, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= bytes[i];
	return any != 0;
}

static bool union_matches(const struct sb_registry_entry *entry,
			  const struct reffs_v2_policy_record *policy)
{
	uint32_t values[SB_REGISTRY_MAX_FLAVORS] = { 0 };
	uint32_t count = 0;

	for (uint32_t i = 0; i < policy->count; i++) {
		const struct reffs_v2_policy_rule *rule = &policy->rules[i];

		for (uint32_t f = 0; f < rule->nflavors; f++) {
			bool seen = false;

			for (uint32_t j = 0; j < count; j++)
				if (values[j] == rule->flavors[f])
					seen = true;
			if (!seen) {
				if (count == SB_REGISTRY_MAX_FLAVORS)
					return false;
				values[count++] = rule->flavors[f];
			}
		}
	}
	return entry->sre_nflavors == count &&
	       !memcmp(entry->sre_flavors, values, sizeof(values));
}

static int read_rules_at(int dirfd, const char *name, uint8_t **bytes_out,
			 size_t *length_out)
{
	struct stat before, after;
	uint8_t *bytes = NULL, extra;
	size_t size, done = 0;
	ssize_t n;
	int fd, ret = 0;

	fd = openat(dirfd, name,
		    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &before) < 0) {
		ret = -errno;
		goto out;
	}
	if (!S_ISREG(before.st_mode) ||
	    before.st_size < (off_t)sizeof(uint32_t) ||
	    (uint64_t)before.st_size > V1_RULES_MAX_LEN) {
		ret = -EBADMSG;
		goto out;
	}
	size = (size_t)before.st_size;
	bytes = malloc(size);
	if (!bytes) {
		ret = -ENOMEM;
		goto out;
	}
	while (done < size) {
		n = read(fd, bytes + done, size - done);
		if (n > 0) {
			done += n;
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	do {
		n = read(fd, &extra, 1);
	} while (n < 0 && errno == EINTR);
	if (n) {
		ret = n < 0 ? -errno : -EBADMSG;
		goto out;
	}
	if (fstat(fd, &after) < 0) {
		ret = -errno;
		goto out;
	}
	if (before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
	    before.st_size != after.st_size)
		ret = -EBADMSG;
out:
	if (close(fd) < 0 && !ret)
		ret = -errno;
	if (ret) {
		free(bytes);
		return ret;
	}
	*bytes_out = bytes;
	*length_out = size;
	return 0;
}

int reffs_v1_policy_stage_at(int dirfd, const struct sb_registry_entry *entry,
			     const uint8_t generation_id[16],
			     struct reffs_v2_policy_record *policy_out,
			     struct reffs_v2_registry_policy_ref *ref_out)
{
	struct reffs_v2_policy_record policy = { 0 };
	struct reffs_v2_registry_policy_ref ref = { 0 };
	uint8_t encoded[REFFS_V2_POLICY_MAX_LEN];
	uint8_t *bytes = NULL;
	char name[64];
	uint32_t count;
	size_t length, written;
	int ret;

	if (dirfd < 0 || !entry || !generation_id || !policy_out || !ref_out ||
	    entry->sre_id < SB_REGISTRY_FIRST_ID ||
	    entry->sre_nflavors > SB_REGISTRY_MAX_FLAVORS ||
	    !nonzero(entry->sre_uuid, sizeof(entry->sre_uuid)))
		return -EINVAL;
	if (snprintf(name, sizeof(name), "sb_%" PRIu64 ".clients",
		     entry->sre_id) >= (int)sizeof(name))
		return -ENAMETOOLONG;
	ret = read_rules_at(dirfd, name, &bytes, &length);
	if (ret == -ENOENT) {
		if (entry->sre_nflavors ||
		    nonzero((const uint8_t *)entry->sre_flavors,
			    sizeof(entry->sre_flavors)))
			return -ENODATA;
		*policy_out = policy;
		*ref_out = ref;
		return 0;
	}
	if (ret)
		return ret;
	memcpy(&count, bytes, sizeof(count));
	if (count > SB_MAX_CLIENT_RULES ||
	    length != sizeof(count) +
			      (size_t)count *
				      sizeof(struct sb_registry_client_rule)) {
		ret = -EBADMSG;
		goto out;
	}
	policy.sb_id = entry->sre_id;
	memcpy(policy.super_id, entry->sre_uuid, 16);
	memcpy(policy.generation_id, generation_id, 16);
	policy.count = count;
	for (uint32_t i = 0; i < count; i++) {
		struct sb_registry_client_rule old;
		struct reffs_v2_policy_rule *rule = &policy.rules[i];

		memcpy(&old, bytes + sizeof(count) + (size_t)i * sizeof(old),
		       sizeof(old));
		memcpy(rule->match, old.srcr_match, sizeof(rule->match));
		rule->flags = old.srcr_flags;
		rule->nflavors = old.srcr_nflavors;
		if (rule->nflavors > SB_REGISTRY_MAX_FLAVORS) {
			ret = -EBADMSG;
			goto out;
		}
		memcpy(rule->flavors, old.srcr_flavors, sizeof(rule->flavors));
	}
	ret = reffs_v2_policy_encode(&policy, encoded, sizeof(encoded),
				     &written);
	if (ret) {
		ret = ret == -EINVAL ? -EBADMSG : ret;
		goto out;
	}
	if (!union_matches(entry, &policy)) {
		ret = -EBADMSG;
		goto out;
	}
	ref.mode = REFFS_V2_POLICY_SIDECAR;
	ref.sidecar_len = written;
	memcpy(ref.generation_id, generation_id, 16);
	memcpy(ref.digest, encoded + written - REFFS_V2_POLICY_SEAL_LEN,
	       REFFS_V2_POLICY_SEAL_LEN);
	*policy_out = policy;
	*ref_out = ref;
out:
	free(bytes);
	return ret;
}
