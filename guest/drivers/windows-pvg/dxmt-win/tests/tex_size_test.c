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
	printf("tex_size_test: %u textures, %u not Metal's number\n", cases, wrong);
	return wrong != 0;
}
