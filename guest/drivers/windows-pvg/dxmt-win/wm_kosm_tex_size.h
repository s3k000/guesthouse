// SPDX-License-Identifier: MIT
// Bytes a tiled texture takes in a Metal heap, for GetResourceAllocationInfo.
// The layout follows ail, Mesa's src/asahi/layout (MIT, Copyright 2022 Alyssa
// Rosenzweig and Asahi Lina), whose cases come from Metal's own textures.
// Nothing asks Metal: the bridge has no record for it, so this has to be an
// upper bound. Too few bytes and Metal writes into the neighbour in the heap
// without a word.

#ifndef WM_KOSM_TEX_SIZE_H
#define WM_KOSM_TEX_SIZE_H

#include <stdint.h>

#define WM_TEX_PAGE	16384u	// one tile
#define WM_TEX_LINE	128u	// between levels

static inline uint64_t wm_tex_up(uint64_t v, uint64_t a)
{
	return (v + a - 1) / a * a;
}

static inline uint32_t wm_tex_pot(uint32_t v)
{
	return v < 2 ? 1 : 1u << (32 - __builtin_clz(v - 1));
}

static inline uint32_t wm_tex_mip(uint32_t v, uint32_t level)
{
	return v >> level ? v >> level : 1;
}

struct wm_tex_shape {
	uint32_t width, height;
	uint32_t slices;	// array layers and cube faces, or the depth
	uint32_t levels, samples;
	uint32_t block_bytes, block_edge;	// edge 1, or 4 for BC formats
};

// Bytes of the levels before `level` in one slice. Every level is in tiles of
// one page, as wide as high or twice as wide, until the smaller side is less
// than a tile. The levels from there on take powers of two.
static inline uint64_t wm_tex_level_offset(const struct wm_tex_shape *s, uint32_t level)
{
	uint32_t bytes = wm_tex_pot(s->block_bytes * s->samples);
	uint32_t texels = 14 - (31 - __builtin_clz(bytes));
	uint32_t tile_w = 1u << ((texels + 1) / 2), tile_h = 1u << (texels / 2);
	uint32_t edge = s->block_edge;
	uint32_t w = (s->width + edge - 1) / edge, h = (s->height + edge - 1) / edge;
	uint32_t tiles_x = (w + tile_w - 1) / tile_w, tiles_y = (h + tile_h - 1) / tile_h;
	uint32_t small = 0, pw = w * edge, ph = h * edge;
	uint64_t offset = 0;

	while ((pw + edge - 1) / edge >= tile_w && (ph + edge - 1) / edge >= tile_h) {
		pw = wm_tex_mip(pw, 1);
		ph = wm_tex_mip(ph, 1);
		small++;
	}
	for (uint32_t l = 0; l < level && l < small; l++) {
		uint32_t rest = (1u << l) - 1;
		uint64_t tiles = ((uint64_t)tiles_x * tiles_y) >> (2 * l);

		if (tiles_x & rest)
			tiles += tiles_y >> l;
		if (tiles_y & rest)
			tiles += tiles_x >> l;
		if ((tiles_x & rest) && (tiles_y & rest))
			tiles++;
		offset += tiles * WM_TEX_PAGE;
	}
	// BC blocks round up first and halve then, texels the other way round.
	w = edge > 1 ? wm_tex_mip(wm_tex_pot(w), small) : wm_tex_pot(wm_tex_mip(w, small));
	h = edge > 1 ? wm_tex_mip(wm_tex_pot(h), small) : wm_tex_pot(wm_tex_mip(h, small));
	for (uint32_t l = small; l < level; l++) {
		offset += wm_tex_up((uint64_t)w * h * bytes, WM_TEX_LINE);
		w = wm_tex_mip(w, 1);
		h = wm_tex_mip(h, 1);
	}
	return offset;
}

// The whole texture, with the compression data behind it: 8 bytes for each
// 16x16 samples, both sides rounded up to a power of two. Whether Metal
// compresses a texture is not known here, so count it always.
static inline uint64_t wm_tex_bytes(const struct wm_tex_shape *s)
{
	uint32_t side = s->width > s->height ? s->width : s->height;
	side = s->slices > side ? s->slices : side;	// a volume's depth counts too
	uint32_t chain = 32 - __builtin_clz(side);
	uint32_t levels = s->levels > 1 ? (s->levels > chain ? s->levels : chain) : 1;
	uint64_t slice = wm_tex_up(wm_tex_level_offset(s, levels), WM_TEX_PAGE);
	uint32_t grid = s->samples > 1 ? 2 : 1, more = s->samples > 4 ? 2 : 1;

	if (s->block_edge == 1)
		for (uint32_t l = 0; l < levels; l++) {
			uint32_t w = wm_tex_pot(wm_tex_mip(s->width, l) * grid * more);
			uint32_t h = wm_tex_pot(wm_tex_mip(s->height, l) * grid);

			slice += wm_tex_up((uint64_t)((w + 15) / 16) * ((h + 15) / 16) * 8, WM_TEX_LINE);
		}
	// Never less than what was reported before the tiles were counted, a page
	// for each level at least: the layout is not measured on every GPU.
	uint64_t plain = 0;

	for (uint32_t l = 0; l < (s->levels ? s->levels : 1); l++)
		plain += wm_tex_up((uint64_t)((wm_tex_mip(s->width, l) + s->block_edge - 1) / s->block_edge) *
				   ((wm_tex_mip(s->height, l) + s->block_edge - 1) / s->block_edge) *
				   s->block_bytes * s->samples, WM_TEX_PAGE);
	return (slice > plain ? slice : plain) * s->slices;
}

#endif
