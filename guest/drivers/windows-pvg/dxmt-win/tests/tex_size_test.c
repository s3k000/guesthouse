// SPDX-License-Identifier: MIT
// Sizes GetResourceAllocationInfo reports for textures in a heap.
// From dxmt-win, run:
//   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I. tests/tex_size_test.c -o /tmp/tex-size-test && /tmp/tex-size-test
// With a file name it checks every case of Mesa's src/asahi/layout/tests/miptree.txt.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "wm_kosm_tex_size.h"

struct offsets {
	uint32_t width, height, levels, bytes, edge, at[5];
};

// Where Metal put levels 1 to 5, from that file (MIT, Copyright 2022 Alyssa
// Rosenzweig and Asahi Lina). Level 1 begins where level 0 ends.
static const struct offsets metal[] = {
	{1023, 1024, 10, 4, 1, {0x400000, 0x500000, 0x540000, 0x550000, 0x554000}},
	{960, 1024, 10, 4, 1, {0x3c0000, 0x4d0000, 0x51c000, 0x530000, 0x534000}},
	{286, 166, 8, 1, 1, {0x18000, 0x20000, 0x22000, 0x22800, 0x22a00}},
	{292, 164, 9, 8, 1, {0x78000, 0xa0000, 0xb0000, 0xb4000, 0xb5000}},
	{284, 916, 10, 8, 1, {0x244000, 0x318000, 0x360000, 0x370000, 0x374000}},
	{60, 920, 10, 8, 1, {0x80000, 0xa0000, 0xa8000, 0xaa000, 0xaa800}},
	{917, 285, 10, 8, 1, {0x21c000, 0x2d0000, 0x308000, 0x31c000, 0x320000}},
	{284, 916, 10, 8, 4, {0x40000, 0x50000, 0x54000, 0x55000, 0x55400}},
	{917, 285, 10, 8, 4, {0x30000, 0x44000, 0x48000, 0x49000, 0x49400}},
};

// Tiles by hand: a texture of one level is whole pages.
static uint64_t pages(uint32_t w, uint32_t h, uint32_t tile_w, uint32_t tile_h)
{
	return (uint64_t)((w + tile_w - 1) / tile_w) * ((h + tile_h - 1) / tile_h) * WM_TEX_PAGE;
}

static int check_file(const char *name)
{
	FILE *f = fopen(name, "r");
	char format[64];
	int c, cases = 0;

	assert(f);
	while ((c = fgetc(f)) != EOF) {
		struct wm_tex_shape s = {.slices = 1, .samples = 1, .block_edge = 1};
		uint32_t at;

		if (c != '{' || fscanf(f, " PIPE_FORMAT_%63[A-Z0-9_], %u, %u, %u, {", format, &s.width, &s.height,
				       &s.levels) != 4)
			continue;
		if (!strcmp(format, "ETC2_RGB8")) {
			s.block_bytes = 8;
			s.block_edge = 4;
		} else {
			s.block_bytes = !strcmp(format, "R8_UNORM") ? 1 : !strcmp(format, "R8G8B8A8_UNORM") ? 4 : 8;
			assert(s.block_bytes != 8 || !strcmp(format, "R16G16B16A16_UNORM"));
		}
		for (uint32_t l = 0; l < s.levels && fscanf(f, " %i ,", (int *)&at) == 1; l++) {
			if (wm_tex_level_offset(&s, l) != at) {
				printf("%s %ux%u level %u: Metal %#x, here %#llx\n", format, s.width, s.height, l, at,
				       (unsigned long long)wm_tex_level_offset(&s, l));
				return 1;
			}
		}
		cases++;
	}
	fclose(f);
	printf("tex_size_test: %d of Metal's textures agree at every level\n", cases);
	return !cases;
}

int main(int argc, char **argv)
{
	if (argc > 1)
		return check_file(argv[1]);
	for (unsigned i = 0; i < sizeof(metal) / sizeof(metal[0]); i++) {
		const struct offsets *m = &metal[i];
		struct wm_tex_shape s = {m->width, m->height, 1, m->levels, 1, m->bytes, m->edge};

		for (unsigned l = 0; l < 5; l++)
			assert(wm_tex_level_offset(&s, l + 1) == m->at[l]);
		assert(wm_tex_bytes(&s) > m->at[4]);
	}
	// Render targets WickedEngine places at 1254x649. Width times height came
	// out below the pages of each of these, by 64 KiB for the first.
	struct wm_tex_shape half = {627, 324, 1, 1, 1, 4, 1}, hdr = {1254, 649, 1, 1, 1, 8, 1},
			    depth = {1254, 649, 1, 5, 1, 4, 1}, mask = {1254, 649, 16, 1, 1, 1, 1};

	assert(pages(627, 324, 64, 64) == 0xf0000);
	assert(wm_tex_bytes(&half) == 0xf0000 + 64 * 32 * 8);
	assert(wm_tex_bytes(&hdr) >= pages(1254, 649, 64, 32));
	assert(wm_tex_bytes(&depth) > pages(1254, 649, 64, 64) * 5 / 4);
	assert(wm_tex_bytes(&mask) >= 16 * pages(1254, 649, 128, 128));
	// Never less than the texels, for any shape a device takes.
	for (uint32_t w = 1; w <= 16384; w = w * 3 / 2 + 1)
		for (uint32_t h = 1; h <= 16384; h = h * 5 / 3 + 1)
			for (uint32_t b = 1; b <= 16; b *= 2)
				for (uint32_t samples = 1; samples <= 8; samples *= 2)
					for (uint32_t bc = 0; bc < 2; bc++) {
						struct wm_tex_shape s = {w, h, 3, 1, samples, b, bc ? 4 : 1};
						uint64_t least = 0;

						if (bc && (samples > 1 || b < 8))
							continue;
						for (uint32_t l = 0; l < 15 && (w >> l || h >> l); l++) {
							uint32_t x = wm_tex_mip(w, l), y = wm_tex_mip(h, l);

							least += 3ull * (bc ? (x + 3) / 4 : x) * (bc ? (y + 3) / 4 : y) * b * samples;
							s.levels = l + 1;
							assert(wm_tex_bytes(&s) >= least);
							assert(wm_tex_bytes(&s) >= 3ull * (l + 1) * WM_TEX_PAGE);
							if (samples > 1)
								break;
						}
					}
	printf("tex_size_test: PASS\n");
	return 0;
}
