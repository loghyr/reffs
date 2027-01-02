/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" /* IWYU pragma: keep */
#endif

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include "reffs/v4_retained_root_codec.h"

#define MANIFEST_MAGIC 0x464d4e34U /* FMN4, candidate only */
#define CURRENT_MAGIC 0x46435534U /* FCU4, candidate only */
#define FORMAT_VERSION 4U
#define COVERAGE_TAG 1U
#define MAX_ALGORITHM 6U /* Current contiguous FFv2 checksum registry. */
#define MAX_STRIDE 4194304U

static const char manifest_domain[] = "REFFS-CHUNK-MANIFEST-V4";
static const char current_domain[] = "REFFS-CHUNK-CURRENT-V4";

static uint16_t get_u16(const uint8_t *p)
{
	return ((uint16_t)p[0] << 8) | p[1];
}

static uint32_t get_u32(const uint8_t *p)
{
	uint32_t value = 0;

	for (unsigned int i = 0; i < 4; i++)
		value = (value << 8) | p[i];
	return value;
}

static uint64_t get_u64(const uint8_t *p)
{
	uint64_t value = 0;

	for (unsigned int i = 0; i < 8; i++)
		value = (value << 8) | p[i];
	return value;
}

static void put_u16(uint8_t *p, uint16_t value)
{
	p[0] = value >> 8;
	p[1] = value;
}

static void put_u32(uint8_t *p, uint32_t value)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = value >> (24 - 8 * i);
}

static void put_u64(uint8_t *p, uint64_t value)
{
	for (unsigned int i = 0; i < 8; i++)
		p[i] = value >> (56 - 8 * i);
}

static bool nonzero(const uint8_t *bytes, size_t length)
{
	uint8_t any = 0;

	for (size_t i = 0; i < length; i++)
		any |= bytes[i];
	return any != 0;
}

static int seal(const char *domain, size_t domain_len, const uint8_t *bytes,
		size_t length, uint8_t digest[32])
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int written = 0;
	int ok;

	if (!ctx)
		return -ENOMEM;
	ok = EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) &&
	     EVP_DigestUpdate(ctx, domain, domain_len) &&
	     EVP_DigestUpdate(ctx, bytes, length) &&
	     EVP_DigestFinal_ex(ctx, digest, &written);
	EVP_MD_CTX_free(ctx);
	return ok && written == 32 ? 0 : -EIO;
}

static bool row_valid(const struct reffs_v4_retained_row *row,
		      uint64_t high_water)
{
	bool visible = nonzero(row->visible_id, sizeof(row->visible_id));
	bool successor = nonzero(row->successor_id, sizeof(row->successor_id));

	return row->index < high_water && row->guard_never_written <= 1 &&
	       row->flags == 0 &&
	       ((row->visible_phase == 0 && !visible) ||
		(row->visible_phase == 3 && visible)) &&
	       ((row->successor_phase == 0 && !successor) ||
		((row->successor_phase == 1 || row->successor_phase == 2) &&
		 successor));
}

static bool manifest_valid(const struct reffs_v4_retained_manifest *manifest)
{
	uint64_t previous = 0;

	if (!nonzero(manifest->store_id, 16) ||
	    !nonzero(manifest->super_id, 16) ||
	    !nonzero(manifest->file_id, 16) ||
	    !nonzero(manifest->manifest_id, 16) || !manifest->inode_no ||
	    !manifest->sequence || !manifest->nominal_stride ||
	    manifest->nominal_stride > MAX_STRIDE ||
	    manifest->checksum_algorithm > MAX_ALGORITHM ||
	    manifest->high_water > REFFS_V4_RETAINED_MAX_ROWS ||
	    manifest->count > REFFS_V4_RETAINED_MAX_ROWS)
		return false;
	for (uint32_t i = 0; i < manifest->count; i++) {
		const struct reffs_v4_retained_row *row = &manifest->rows[i];

		if ((i && row->index <= previous) ||
		    !row_valid(row, manifest->high_water))
			return false;
		previous = row->index;
	}
	return true;
}

static bool row_equal(const struct reffs_v4_retained_row *a,
		      const struct reffs_v4_retained_row *b)
{
	return a->index == b->index &&
	       !memcmp(a->visible_id, b->visible_id, sizeof(a->visible_id)) &&
	       !memcmp(a->successor_id, b->successor_id,
		       sizeof(a->successor_id)) &&
	       !memcmp(a->predecessor_id, b->predecessor_id,
		       sizeof(a->predecessor_id)) &&
	       a->guard_generation == b->guard_generation &&
	       a->guard_writer == b->guard_writer &&
	       a->guard_never_written == b->guard_never_written &&
	       a->successor_phase == b->successor_phase &&
	       a->visible_phase == b->visible_phase && a->flags == b->flags;
}

static bool row_selects_new_generation(const struct reffs_v4_retained_row *old,
				       const struct reffs_v4_retained_row *next)
{
	const uint8_t *selected[] = { next->visible_id, next->successor_id };

	for (size_t i = 0; i < 2; i++) {
		if (!nonzero(selected[i], 16))
			continue;
		if (!old || (memcmp(selected[i], old->visible_id, 16) &&
			     memcmp(selected[i], old->successor_id, 16) &&
			     memcmp(selected[i], old->predecessor_id, 16)))
			return true;
	}
	return false;
}

int reffs_v4_retained_write_delta_validate(
	const struct reffs_v4_retained_manifest *prior,
	const struct reffs_v4_retained_manifest *next,
	const uint64_t *changed_indices, uint32_t changed_count)
{
	uint32_t old_pos = 0, new_pos = 0, changed_pos = 0;

	if (!prior || !next || !changed_indices || !changed_count ||
	    !manifest_valid(prior) || !manifest_valid(next) ||
	    changed_count > next->count)
		return -EINVAL;
	for (uint32_t i = 0; i < changed_count; i++) {
		if (changed_indices[i] >= next->high_water ||
		    (i && changed_indices[i] <= changed_indices[i - 1]))
			return -EINVAL;
	}
	if (prior->sequence == UINT64_MAX ||
	    next->sequence != prior->sequence + 1 ||
	    !memcmp(prior->manifest_id, next->manifest_id, 16) ||
	    memcmp(prior->store_id, next->store_id, 16) ||
	    memcmp(prior->super_id, next->super_id, 16) ||
	    memcmp(prior->file_id, next->file_id, 16) ||
	    prior->inode_no != next->inode_no ||
	    prior->nominal_stride != next->nominal_stride ||
	    prior->checksum_algorithm != next->checksum_algorithm ||
	    next->high_water < prior->high_water)
		return -EBADMSG;
	/* A WRITE extends coverage only through its last accepted index. */
	uint64_t required_high_water = changed_indices[changed_count - 1] + 1;

	if (required_high_water < prior->high_water)
		required_high_water = prior->high_water;
	if (next->high_water != required_high_water)
		return -EBADMSG;
	while (old_pos < prior->count || new_pos < next->count) {
		const struct reffs_v4_retained_row *old_row =
			old_pos < prior->count ? &prior->rows[old_pos] : NULL;
		const struct reffs_v4_retained_row *new_row =
			new_pos < next->count ? &next->rows[new_pos] : NULL;
		bool differs;

		/* A WRITE overlay cannot remove a previously retained row. */
		if (old_row && (!new_row || old_row->index < new_row->index))
			return -EBADMSG;
		differs = !old_row || old_row->index != new_row->index ||
			  !row_equal(old_row, new_row);
		if (changed_pos < changed_count &&
		    changed_indices[changed_pos] == new_row->index) {
			if (!differs ||
			    !row_selects_new_generation(old_row, new_row))
				return -EBADMSG;
			changed_pos++;
		} else if (differs) {
			return -EBADMSG;
		}
		if (old_row && old_row->index == new_row->index)
			old_pos++;
		new_pos++;
	}
	return changed_pos == changed_count ? 0 : -EBADMSG;
}

int reffs_v4_retained_lifecycle_delta_validate(
	const struct reffs_v4_retained_manifest *prior,
	const struct reffs_v4_retained_manifest *next,
	enum reffs_v4_retained_lifecycle_step step,
	const uint64_t *changed_indices, uint32_t changed_count)
{
	uint32_t changed_pos = 0;

	if (!prior || !next || !changed_indices || !changed_count ||
	    !manifest_valid(prior) || !manifest_valid(next) ||
	    changed_count > prior->count ||
	    (step != REFFS_V4_RETAINED_FINALIZE &&
	     step != REFFS_V4_RETAINED_COMMIT))
		return -EINVAL;
	for (uint32_t i = 0; i < changed_count; i++) {
		if (changed_indices[i] >= prior->high_water ||
		    (i && changed_indices[i] <= changed_indices[i - 1]))
			return -EINVAL;
	}
	if (prior->sequence == UINT64_MAX ||
	    next->sequence != prior->sequence + 1 ||
	    !memcmp(prior->manifest_id, next->manifest_id, 16) ||
	    memcmp(prior->store_id, next->store_id, 16) ||
	    memcmp(prior->super_id, next->super_id, 16) ||
	    memcmp(prior->file_id, next->file_id, 16) ||
	    prior->inode_no != next->inode_no ||
	    prior->nominal_stride != next->nominal_stride ||
	    prior->checksum_algorithm != next->checksum_algorithm ||
	    prior->high_water != next->high_water ||
	    prior->count != next->count)
		return -EBADMSG;
	for (uint32_t i = 0; i < prior->count; i++) {
		const struct reffs_v4_retained_row *old = &prior->rows[i];
		const struct reffs_v4_retained_row *row = &next->rows[i];
		struct reffs_v4_retained_row expected = *old;

		if (row->index != old->index)
			return -EBADMSG;
		if (changed_pos < changed_count &&
		    changed_indices[changed_pos] == old->index) {
			if (step == REFFS_V4_RETAINED_FINALIZE) {
				if (old->successor_phase != 1)
					return -EBADMSG;
				expected.successor_phase = 2;
			} else {
				if (old->successor_phase != 2 ||
				    nonzero(old->predecessor_id, 16))
					return -EBADMSG;
				memcpy(expected.predecessor_id, old->visible_id,
				       16);
				memcpy(expected.visible_id, old->successor_id,
				       16);
				memset(expected.successor_id, 0, 16);
				expected.visible_phase = 3;
				expected.successor_phase = 0;
			}
			changed_pos++;
		}
		if (!row_equal(&expected, row))
			return -EBADMSG;
	}
	return changed_pos == changed_count ? 0 : -EBADMSG;
}

static void encode_row(uint8_t *p, const struct reffs_v4_retained_row *row)
{
	put_u64(p, row->index);
	memcpy(p + 8, row->visible_id, 16);
	memcpy(p + 24, row->successor_id, 16);
	memcpy(p + 40, row->predecessor_id, 16);
	put_u32(p + 56, row->guard_generation);
	put_u32(p + 60, row->guard_writer);
	p[64] = row->guard_never_written;
	p[65] = row->successor_phase;
	p[66] = row->visible_phase;
	p[67] = 0;
	put_u32(p + 68, row->flags);
}

static void decode_row(struct reffs_v4_retained_row *row, const uint8_t *p)
{
	row->index = get_u64(p);
	memcpy(row->visible_id, p + 8, 16);
	memcpy(row->successor_id, p + 24, 16);
	memcpy(row->predecessor_id, p + 40, 16);
	row->guard_generation = get_u32(p + 56);
	row->guard_writer = get_u32(p + 60);
	row->guard_never_written = p[64];
	row->successor_phase = p[65];
	row->visible_phase = p[66];
	row->flags = get_u32(p + 68);
}

int reffs_v4_retained_manifest_encode(
	const struct reffs_v4_retained_manifest *manifest, uint8_t *bytes,
	size_t capacity, size_t *length)
{
	uint8_t *staged;
	size_t size;
	int ret;

	if (!manifest || !bytes || !length || !manifest_valid(manifest))
		return -EINVAL;
	size = REFFS_V4_RETAINED_MANIFEST_HEADER +
	       (size_t)manifest->count * REFFS_V4_RETAINED_MANIFEST_ROW +
	       REFFS_V4_RETAINED_MANIFEST_SEAL;
	if (capacity < size)
		return -ENOSPC;
	staged = calloc(1, size);
	if (!staged)
		return -ENOMEM;
	put_u32(staged, MANIFEST_MAGIC);
	put_u16(staged + 4, FORMAT_VERSION);
	put_u16(staged + 6, COVERAGE_TAG);
	put_u32(staged + 8, REFFS_V4_RETAINED_MANIFEST_HEADER);
	put_u64(staged + 12, size);
	memcpy(staged + 20, manifest->store_id, 16);
	memcpy(staged + 36, manifest->super_id, 16);
	memcpy(staged + 52, manifest->file_id, 16);
	memcpy(staged + 68, manifest->manifest_id, 16);
	put_u64(staged + 84, manifest->inode_no);
	put_u64(staged + 92, manifest->sequence);
	put_u32(staged + 100, manifest->nominal_stride);
	put_u32(staged + 104, manifest->checksum_algorithm);
	put_u64(staged + 108, manifest->high_water);
	put_u32(staged + 116, manifest->count);
	for (uint32_t i = 0; i < manifest->count; i++)
		encode_row(staged + REFFS_V4_RETAINED_MANIFEST_HEADER +
				   (size_t)i * REFFS_V4_RETAINED_MANIFEST_ROW,
			   &manifest->rows[i]);
	ret = seal(manifest_domain, sizeof(manifest_domain) - 1, staged,
		   size - REFFS_V4_RETAINED_MANIFEST_SEAL,
		   staged + size - REFFS_V4_RETAINED_MANIFEST_SEAL);
	if (!ret) {
		memcpy(bytes, staged, size);
		*length = size;
	}
	free(staged);
	return ret;
}

int reffs_v4_retained_manifest_decode(const uint8_t *bytes, size_t length,
				      uint32_t max_rows,
				      struct reffs_v4_retained_manifest **result)
{
	struct reffs_v4_retained_manifest *manifest;
	uint8_t digest[32];
	uint32_t count;
	int ret;

	if (!bytes || !result || max_rows > REFFS_V4_RETAINED_MAX_ROWS ||
	    length < REFFS_V4_RETAINED_MANIFEST_HEADER +
			     REFFS_V4_RETAINED_MANIFEST_SEAL ||
	    length > REFFS_V4_RETAINED_MAX_LEN)
		return -EINVAL;
	if (get_u32(bytes) != MANIFEST_MAGIC ||
	    get_u16(bytes + 4) != FORMAT_VERSION ||
	    get_u16(bytes + 6) != COVERAGE_TAG ||
	    get_u32(bytes + 8) != REFFS_V4_RETAINED_MANIFEST_HEADER ||
	    get_u64(bytes + 12) != length || get_u32(bytes + 120) != 0)
		return -EBADMSG;
	count = get_u32(bytes + 116);
	if (count > max_rows ||
	    length != REFFS_V4_RETAINED_MANIFEST_HEADER +
			      (size_t)count * REFFS_V4_RETAINED_MANIFEST_ROW +
			      REFFS_V4_RETAINED_MANIFEST_SEAL)
		return -EBADMSG;
	ret = seal(manifest_domain, sizeof(manifest_domain) - 1, bytes,
		   length - REFFS_V4_RETAINED_MANIFEST_SEAL, digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + length - 32, 32))
		return -EBADMSG;
	manifest = calloc(1, sizeof(*manifest) +
				     (size_t)count * sizeof(manifest->rows[0]));
	if (!manifest)
		return -ENOMEM;
	memcpy(manifest->store_id, bytes + 20, 16);
	memcpy(manifest->super_id, bytes + 36, 16);
	memcpy(manifest->file_id, bytes + 52, 16);
	memcpy(manifest->manifest_id, bytes + 68, 16);
	manifest->inode_no = get_u64(bytes + 84);
	manifest->sequence = get_u64(bytes + 92);
	manifest->nominal_stride = get_u32(bytes + 100);
	manifest->checksum_algorithm = get_u32(bytes + 104);
	manifest->high_water = get_u64(bytes + 108);
	manifest->count = count;
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *row = bytes + REFFS_V4_RETAINED_MANIFEST_HEADER +
				     (size_t)i * REFFS_V4_RETAINED_MANIFEST_ROW;

		if (row[67]) {
			free(manifest);
			return -EBADMSG;
		}
		decode_row(&manifest->rows[i], row);
	}
	if (!manifest_valid(manifest)) {
		free(manifest);
		return -EBADMSG;
	}
	*result = manifest;
	return 0;
}

void reffs_v4_retained_manifest_free(struct reffs_v4_retained_manifest *manifest)
{
	free(manifest);
}

static bool current_valid(const struct reffs_v4_retained_current *current)
{
	return nonzero(current->store_id, 16) &&
	       nonzero(current->file_id, 16) &&
	       nonzero(current->manifest_id, 16) && current->sequence;
}

int reffs_v4_retained_current_encode(
	const struct reffs_v4_retained_current *current,
	uint8_t bytes[REFFS_V4_RETAINED_CURRENT_LEN])
{
	uint8_t staged[REFFS_V4_RETAINED_CURRENT_LEN] = { 0 };
	int ret;

	if (!current || !bytes || !current_valid(current))
		return -EINVAL;
	put_u32(staged, CURRENT_MAGIC);
	put_u16(staged + 4, FORMAT_VERSION);
	put_u16(staged + 6, COVERAGE_TAG);
	memcpy(staged + 8, current->store_id, 16);
	memcpy(staged + 24, current->file_id, 16);
	memcpy(staged + 40, current->manifest_id, 16);
	put_u64(staged + 56, current->sequence);
	memcpy(staged + 64, current->manifest_digest, 32);
	ret = seal(current_domain, sizeof(current_domain) - 1, staged, 96,
		   staged + 96);
	if (!ret)
		memcpy(bytes, staged, sizeof(staged));
	return ret;
}

int reffs_v4_retained_current_decode(const uint8_t *bytes, size_t length,
				     struct reffs_v4_retained_current *current)
{
	struct reffs_v4_retained_current staged;
	uint8_t digest[32];
	int ret;

	if (!bytes || !current || length != REFFS_V4_RETAINED_CURRENT_LEN)
		return -EINVAL;
	if (get_u32(bytes) != CURRENT_MAGIC ||
	    get_u16(bytes + 4) != FORMAT_VERSION ||
	    get_u16(bytes + 6) != COVERAGE_TAG)
		return -EBADMSG;
	ret = seal(current_domain, sizeof(current_domain) - 1, bytes, 96,
		   digest);
	if (ret)
		return ret;
	if (CRYPTO_memcmp(digest, bytes + 96, 32))
		return -EBADMSG;
	memcpy(staged.store_id, bytes + 8, 16);
	memcpy(staged.file_id, bytes + 24, 16);
	memcpy(staged.manifest_id, bytes + 40, 16);
	staged.sequence = get_u64(bytes + 56);
	memcpy(staged.manifest_digest, bytes + 64, 32);
	if (!current_valid(&staged))
		return -EBADMSG;
	*current = staged;
	return 0;
}
