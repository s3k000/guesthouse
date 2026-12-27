// SPDX-License-Identifier: MIT
// Formats by class, for tex_size_test.c and tex_sizes.m. The numbers are
// Metal's pixel formats, the classes those of wm_kosm_bpp and wm_kosm_bc_bytes.
#pragma once
#include "../wm_kosm_tex_size.h"

struct tex_case {
	uint32_t type, format, width, height, depth, layers, levels, samples, usage;
};

static inline bool tex_blocks(uint32_t f) { return f >= 130 && f <= 153; }
static inline bool tex_depth(uint32_t f) { return f >= 250 && f <= 260; }

static inline uint32_t tex_bytes(uint32_t f)
{
	if (tex_blocks(f))
		return f <= 131 || f == 140 || f == 141 ? 8 : 16;
	if (f <= 14 || f == 253)
		return 1;
	if (f <= 43 || f == 250)
		return 2;
	if (f <= 94 || f == 252 || f == 260 || f == 554 || f == 555)
		return 4;	// 260: its stencil is a plane of its own
	return f <= 115 || f == 552 || f == 553 ? 8 : 16;
}

static inline struct wm_tex_shape tex_shape(const struct tex_case *c)
{
	bool array = c->type == 3 || c->type == 8, cube = c->type == 5 || c->type == 6;

	return (struct wm_tex_shape){
		.width = c->width, .height = c->height, .depth = c->type == 7 ? c->depth : 0,
		.layers = cube ? 6 * c->layers : array ? c->layers : 0, .levels = c->levels, .samples = c->samples,
		.block_bytes = tex_bytes(c->format), .block_edge = tex_blocks(c->format) ? 4 : 1,
		.stencil = c->format == 260,
	};
}

// Bit 16 of the usage: views with another format.
static inline bool tex_compressed(const struct tex_case *c)
{
	return tex_depth(c->format) || !(c->usage & 16);
}
