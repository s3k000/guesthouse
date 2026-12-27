// SPDX-License-Identifier: MIT
// Sizes GetResourceAllocationInfo reports for textures in a heap, against what
// Metal on an M6 with macOS 27.3 answered (tex_sizes.m).
// From dxmt-win, run:
//   cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -I. tests/tex_size_test.c -o /tmp/tex-size-test && /tmp/tex-size-test tests/tex_sizes_m6.txt
#include <assert.h>
#include <stdio.h>

#include "tex_sizes.h"

int main(int argc, char **argv)
{
	FILE *f = argc == 2 ? fopen(argv[1], "r") : NULL;
	struct tex_case c;
	unsigned long long metal;
	unsigned cases = 0, wrong = 0;

	if (!f) {
		fprintf(stderr, "usage: %s tests/tex_sizes_m6.txt\n", argv[0]);
		return 2;
	}
	while (fscanf(f, "%u %u %u %u %u %u %u %u %u %llu", &c.type, &c.format, &c.width, &c.height, &c.depth, &c.layers,
		      &c.levels, &c.samples, &c.usage, &metal) == 10) {
		struct wm_tex_shape s = tex_shape(&c);
		unsigned long long here = wm_tex_bytes(&s, tex_compressed(&c));

		cases++;
		if (here != metal || wm_tex_bytes(&s, true) < metal) {
			if (wrong++ < 10)
				printf("type %u format %u %ux%ux%u layers %u levels %u samples %u usage %u: Metal %llu, here %llu\n",
				       c.type, c.format, c.width, c.height, c.depth, c.layers, c.levels, c.samples, c.usage, metal, here);
		}
	}
	assert(feof(f) && cases > 900);
	fclose(f);
	// The largest texture there is must not wrap.
	struct wm_tex_shape most = {.width = 16384, .height = 16384, .layers = 2048, .levels = 15, .samples = 1,
				    .block_bytes = 16, .block_edge = 1};

	assert(wm_tex_bytes(&most, true) > 2048ull * 16384 * 16384 * 16);
	// What cannot be has no size, and never a small one.
	const struct wm_tex_shape fine = {.width = 64, .height = 64, .levels = 1, .samples = 1, .block_bytes = 16, .block_edge = 1};
	struct wm_tex_shape odd[14];

	for (int i = 0; i < 14; i++)
		odd[i] = fine;
	odd[0].samples = 2048;
	odd[1].samples = 3;
	odd[2].samples = 0;
	odd[3].samples = 16;
	odd[4].width = 0x80000001u, odd[4].levels = 2;
	odd[5].width = 0xffffffffu, odd[5].height = 4, odd[5].block_edge = 4;
	odd[6].width = 0x40000000u, odd[6].samples = 8;
	odd[7].width = 16385;
	odd[8].height = 0;
	odd[9].width = 0;
	odd[10].depth = 0xffffffffu, odd[10].levels = 3;
	odd[11].layers = 0x10000000u;
	odd[12].block_bytes = 0;
	odd[13].block_bytes = 32;
	for (int i = 0; i < 14; i++)
		assert(wm_tex_bytes(&odd[i], true) == WM_TEX_NONE && wm_tex_bytes(&odd[i], false) == WM_TEX_NONE);
	assert(wm_tex_bytes(&fine, true) < 1 << 20);
	// Every number of levels, the most there are and more.
	for (uint32_t levels = 0; levels < 40; levels++) {
		most.levels = levels, most.layers = 1;
		assert(wm_tex_bytes(&most, true) != WM_TEX_NONE && wm_tex_bytes(&most, true) >= 16384ull * 16384 * 16);
	}
	printf("tex_size_test: %u textures, %u not Metal's number\n", cases, wrong);
	return wrong != 0;
}
