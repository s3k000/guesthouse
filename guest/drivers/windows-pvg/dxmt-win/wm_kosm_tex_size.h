// SPDX-License-Identifier: MIT
// Bytes a tiled texture takes in a Metal heap, for GetResourceAllocationInfo.
//
// Metal packs textures by its own heapTextureSizeAndAlign and does not say when
// one runs into its neighbour. The bridge has no record to ask it, so the
// answer is computed here. The rule gives Metal's own number for each of 2.2
// million textures on an M6: all formats we place, every kind of texture,
// levels, layers, samples and usage. tests/tex_sizes.m asks another Mac.
//
// The levels follow ail, Mesa's src/asahi/layout (MIT, Copyright 2022 Alyssa
// Rosenzweig and Asahi Lina).

#ifndef WM_KOSM_TEX_SIZE_H
#define WM_KOSM_TEX_SIZE_H

#include <stdbool.h>
#include <stdint.h>

#define WM_TEX_PAGE	16384u	// one tile
#define WM_TEX_LINE	128u	// between levels
#define WM_TEX_PACKED	2048u	// where compressed data starts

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

// What wm_tex_bytes says of a texture that cannot be.
#define WM_TEX_NONE	(~0ull)
#define WM_TEX_MOST_SIDE	16384u

struct wm_tex_shape {
	uint32_t width, height;
	uint32_t depth;		// of a volume, else 0
	uint32_t layers;	// of an array or cube, faces counted, else 0
	uint32_t levels, samples;
	uint32_t block_bytes, block_edge;	// edge 1, or 4 for BC formats
	bool stencil;		// a second plane with one byte a texel
};

// Bytes of the levels before `level` in one slice, not compressed. Every level
// is in tiles of one page, as wide as high or twice as wide, until the smaller
// side is less than a tile. The levels from there on take powers of two.
static inline uint64_t wm_tex_level_offset(const struct wm_tex_shape *s, uint32_t texel, uint32_t level)
{
	uint32_t bytes = wm_tex_pot(texel * s->samples);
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

static inline uint64_t wm_tex_plane(const struct wm_tex_shape *s, uint32_t texel, bool compressed)
{
	uint32_t side = s->width > s->height ? s->width : s->height;
	uint32_t slices = s->depth ? s->depth : s->layers ? s->layers : 1;
	uint64_t slice = 0, packed = 0;

	side = s->depth > side ? s->depth : side;
	// With more than one level Metal makes room for all there can be.
	uint32_t levels = s->levels > 1 ? 32 - __builtin_clz(side) : 1;

	// Compression counts in a grid that each sample widens, and the second
	// half of a 16 byte texel as well: 2 is 1x2, 4 is 2x2, 8 is 2x4, 16 is 4x4.
	uint32_t parts = s->samples * (texel > 8 ? 2 : 1);
	uint32_t w = s->width * (parts >= 16 ? 4 : parts >= 4 ? 2 : 1);
	uint32_t h = s->height * (parts >= 8 ? 4 : parts >= 2 ? 2 : 1);

	compressed = compressed && s->block_edge == 1 && w >= 16 && h >= 16;
	for (uint32_t l = 0; l < levels; l++) {
		if (compressed && wm_tex_mip(w, l) >= 16 && wm_tex_mip(h, l) >= 16)
			slice = wm_tex_up(slice, WM_TEX_PACKED);
		slice += wm_tex_level_offset(s, texel, l + 1) - wm_tex_level_offset(s, texel, l);
	}
	// Behind the texels 8 bytes for each 16x16 of the grid, both sides a power
	// of two, down to the level with less than one.
	w = (uint32_t)wm_tex_up(w, 16);
	h = (uint32_t)wm_tex_up(h, 16);
	side = w > h ? w : h;
	for (uint32_t l = 0; compressed && l < levels && side >> l >= 16; l++) {
		packed += wm_tex_up((uint64_t)((wm_tex_pot(w) + 15) / 16) * ((wm_tex_pot(h) + 15) / 16) * 8, WM_TEX_LINE);
		w = (w + 1) / 2;
		h = (h + 1) / 2;
	}
	if (s->depth || s->layers)
		slice = wm_tex_up(slice, levels > 1 && slice > WM_TEX_PAGE ? WM_TEX_PAGE :
					 compressed ? WM_TEX_PACKED : WM_TEX_LINE);
	return (slice + packed) * slices;
}

// Beyond these the arithmetic below would wrap, and the answer be too small.
static inline bool wm_tex_possible(const struct wm_tex_shape *s)
{
	return s->width && s->width <= WM_TEX_MOST_SIDE && s->height && s->height <= WM_TEX_MOST_SIDE &&
	       s->depth <= WM_TEX_MOST_SIDE && s->layers <= WM_TEX_MOST_SIDE &&
	       (s->samples == 1 || s->samples == 2 || s->samples == 4 || s->samples == 8) &&
	       s->block_bytes && s->block_bytes <= 16 && (s->block_edge == 1 || s->block_edge == 4);
}

// Metal's number. It compresses depth always, and colour unless a view with
// another format is allowed (MTLTextureUsagePixelFormatView). Compressed is
// never the smaller one, for a caller that does not want to depend on that.
static inline uint64_t wm_tex_bytes(const struct wm_tex_shape *s, bool compressed)
{
	if (!wm_tex_possible(s))
		return WM_TEX_NONE;
	uint64_t bytes = wm_tex_plane(s, s->block_bytes, compressed);

	return s->stencil ? wm_tex_up(bytes, WM_TEX_PAGE) + wm_tex_plane(s, 1, compressed) : bytes;
}

#endif
