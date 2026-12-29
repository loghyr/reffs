/* SPDX-FileCopyrightText: 2026 Tom Haynes <loghyr@gmail.com> */
/* SPDX-License-Identifier: AGPL-3.0-or-later */

#ifdef HAVE_CONFIG_H
#include "config.h" // IWYU pragma: keep
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "reffs/coding_spec.h"
#include "reffs/backend.h"
#include "reffs/layout_segment.h"

struct layout_segments *layout_segments_alloc(void)
{
	return calloc(1, sizeof(struct layout_segments));
}

void layout_segments_free(struct layout_segments *lss)
{
	if (!lss)
		return;

	for (uint32_t i = 0; i < lss->lss_count; i++)
		free(lss->lss_segs[i].ls_files);
	free(lss->lss_segs);
	free(lss);
}

int layout_segments_add(struct layout_segments *lss,
			const struct layout_segment *seg)
{
	struct layout_segment *new_segs;
	uint32_t n = lss->lss_count + 1;

	new_segs = realloc(lss->lss_segs, n * sizeof(*new_segs));
	if (!new_segs)
		return -ENOMEM;

	lss->lss_segs = new_segs;
	lss->lss_segs[lss->lss_count] = *seg;
	lss->lss_count = n;
	atomic_fetch_add_explicit(&lss->lss_gen, 1, memory_order_relaxed);
	return 0;
}

bool layout_segment_encoding_valid(const struct layout_segment *seg)
{
	enum reffs_encoding_type type;

	if (!seg || !seg->ls_k || !seg->ls_nfiles ||
	    seg->ls_nfiles > LAYOUT_SEG_MAX_FILES)
		return false;
	type = (enum reffs_encoding_type)seg->ls_encoding_type;
	switch (type) {
	case REFFS_ENCODING_PASSTHROUGH:
	case REFFS_ENCODING_MOJETTE_SYSTEMATIC:
	case REFFS_ENCODING_MOJETTE_NON_SYSTEMATIC:
	case REFFS_ENCODING_RS_VANDERMONDE:
	case REFFS_ENCODING_REPLICATED:
	case REFFS_ENCODING_XOR_PARITY:
	case REFFS_ENCODING_LINUX_MD_RAID:
#ifdef REFFS_ENABLE_PRIVATE_ENCODINGS
	case REFFS_ENCODING_HAMMERSPACE_SNAPRAID_CAUCHY:
	case REFFS_ENCODING_HAMMERSPACE_ISA_L_RS:
#endif
		break;
	default:
		return false;
	}
	if (!reffs_coding_spec_shape_ok(type, seg->ls_k, seg->ls_m))
		return false;
	if (type == REFFS_ENCODING_PASSTHROUGH)
		return seg->ls_k == seg->ls_nfiles;
	return (uint32_t)seg->ls_k + seg->ls_m <= seg->ls_nfiles;
}

int layout_segments_disk_format(const struct layout_segments *lss)
{
	bool known = false, unknown = false;

	if (!lss || !lss->lss_count)
		return REFFS_DISK_VERSION_1;
	if (!lss->lss_segs)
		return -EINVAL;
	for (uint32_t i = 0; i < lss->lss_count; i++) {
		const struct layout_segment *seg = &lss->lss_segs[i];

		if (seg->ls_encoding_type == LAYOUT_ENCODING_UNKNOWN)
			unknown = true;
		else if (layout_segment_encoding_valid(seg))
			known = true;
		else
			return -EINVAL;
		if (known && unknown)
			return -EINVAL;
	}
	int format = known ? REFFS_DISK_VERSION_2 : REFFS_DISK_VERSION_1;

	uint32_t saved_format = atomic_load_explicit(&lss->lss_disk_version,
						  memory_order_relaxed);

	if (saved_format && saved_format != (uint32_t)format)
		return -EINVAL;
	return format;
}
