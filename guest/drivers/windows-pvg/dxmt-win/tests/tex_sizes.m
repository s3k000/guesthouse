// SPDX-License-Identifier: MIT
// Asks this Mac how many bytes textures take in a heap and compares
// wm_kosm_tex_size.h. It makes no queue, no heap and no texture. From dxmt-win:
//   clang -fobjc-arc -O2 -Wall -Wextra -Werror -framework Foundation -framework Metal tests/tex_sizes.m -o /tmp/tex-sizes
//   /tmp/tex-sizes check   every case, about two million
//   /tmp/tex-sizes table   the lines of tests/tex_sizes_m6.txt
//
// The descriptor is the one the helper creates a placed texture with
// (kh_x_texture_heap in Mesa's src/kosmickrisp/bridge/remote/host), whose
// heap is private, untracked and has the default CPU cache mode.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include "tex_sizes.h"

static bool table;
static uint64_t asked, other, small;

static void ask(id<MTLDevice> dev, struct tex_case c)
{
	@autoreleasepool {
		MTLTextureDescriptor *d = [MTLTextureDescriptor new];

		d.textureType = (MTLTextureType)c.type;
		d.pixelFormat = (MTLPixelFormat)c.format;
		d.width = c.width;
		d.height = c.height;
		d.depth = c.depth;
		d.arrayLength = c.layers;
		d.mipmapLevelCount = c.levels;
		d.sampleCount = c.samples;
		d.usage = (MTLTextureUsage)c.usage;
		d.allowGPUOptimizedContents = YES;
		d.resourceOptions = MTLResourceStorageModePrivate | MTLResourceHazardTrackingModeUntracked;
		d.hazardTrackingMode = MTLHazardTrackingModeUntracked;

		MTLSizeAndAlign real = [dev heapTextureSizeAndAlignWithDescriptor:d];
		struct wm_tex_shape s = tex_shape(&c);
		bool differs = wm_tex_bytes(&s, tex_compressed(&c)) != real.size;
		bool less = wm_tex_bytes(&s, true) < real.size || real.align > WM_TEX_PAGE;

		asked++;
		other += differs;
		small += less;
		if (table) {
			// Spread evenly, by a hash of the case, with the rare kinds more often.
			uint32_t h = 2166136261u;
			const uint32_t *w = (const uint32_t *)&c;

			for (unsigned i = 0; i < sizeof(c) / 4; i++)
				h = (h ^ w[i]) * 16777619u;
			h ^= h >> 15;
			if (h % (c.type == 2 && c.levels == 1 ? 300 : c.width == c.height ? 1300 : 3600))
				return;
		} else if (!(differs || less) || other + small > 40) {
			return;
		}
		printf("%u %u %u %u %u %u %u %u %u %lu\n", c.type, c.format, c.width, c.height, c.depth, c.layers, c.levels,
		       c.samples, c.usage, (unsigned long)real.size);
	}
}

static uint32_t chain(uint32_t w, uint32_t h, uint32_t d)
{
	uint32_t m = w > h ? w : h;

	return 32 - __builtin_clz(d > m ? d : m);
}

// One format at one size in every form it can be placed in.
static void forms(id<MTLDevice> dev, uint32_t f, uint32_t w, uint32_t h)
{
	// Read 1, write 2, target 4, format view 16, atomic 32. D3D12 textures have
	// the view always (d3d12_texture.cpp).
	static const uint32_t usages[] = {1, 17, 5, 21, 20, 3, 19, 23, 51, 55};
	bool atomic = f == 53 || f == 54 || f == 103;

	for (unsigned u = 0; u < sizeof(usages) / 4; u++) {
		uint32_t usage = usages[u], full = chain(w, h, 1), some[4] = {1, 2, full / 2 + 1, full};

		if ((usage & 32 && !atomic) || (tex_blocks(f) && usage & 38) || (tex_depth(f) && usage & 34))
			continue;
		for (int l = 0; l < 4; l++) {
			uint32_t levels = some[l] > full ? full : some[l];

			if (l && levels == some[l - 1])
				continue;
			ask(dev, (struct tex_case){2, f, w, h, 1, 1, levels, 1, usage});
			for (uint32_t layers = 2; layers <= 16; layers = layers == 2 ? 6 : layers + 10)
				ask(dev, (struct tex_case){3, f, w, h, 1, layers, levels, 1, usage});
			if (w == h) {
				ask(dev, (struct tex_case){5, f, w, h, 1, 1, levels, 1, usage});
				ask(dev, (struct tex_case){6, f, w, h, 1, 3, levels, 1, usage});
			}
		}
		if (!tex_blocks(f) && !(usage & 34))
			for (uint32_t samples = 2; samples <= 8; samples *= 2) {
				if (![dev supportsTextureSampleCount:samples])
					continue;
				ask(dev, (struct tex_case){4, f, w, h, 1, 1, 1, samples, usage});
				ask(dev, (struct tex_case){8, f, w, h, 1, 3, 1, samples, usage});
			}
		if (!tex_depth(f) && w <= 2048 && h <= 2048)
			for (uint32_t d = 1; d <= 64; d = d == 1 ? 5 : d == 5 ? 16 : d * 4) {
				ask(dev, (struct tex_case){7, f, w, h, d, 1, 1, 1, usage});
				if (chain(w, h, d) > 1)
					ask(dev, (struct tex_case){7, f, w, h, d, 1, chain(w, h, d), 1, usage});
			}
	}
}

int main(int argc, char **argv)
{
	static const uint32_t formats[] = {1, 10, 11, 12, 13, 14, 20, 22, 23, 24, 25, 30, 31, 32, 33, 34, 40, 41, 42, 43,
		53, 54, 55, 60, 62, 63, 64, 65, 70, 71, 72, 73, 74, 80, 81, 90, 91, 92, 93, 94, 103, 104, 105, 110, 112, 113,
		114, 115, 123, 124, 125, 552, 553, 554, 555, 250, 252, 253, 260, 130, 131, 132, 133, 134, 135, 140, 141, 142,
		143, 150, 151, 152, 153};
	static const uint32_t few[][2] = {{1, 1}, {5, 3}, {16, 16}, {17, 33}, {128, 64}, {313, 162}, {627, 324}, {1254, 649},
					  {1920, 1080}, {2560, 1440}, {1024, 1024}, {4096, 4096}};
	static const uint32_t classes[] = {10, 25, 92, 115, 125, 252, 253, 260, 130, 152};
	static const uint32_t sides[] = {1, 2, 3, 7, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 127, 128, 129, 161, 255, 256, 257,
					 313, 324, 511, 513, 627, 649, 720, 960, 1024, 1080, 1254, 1920, 2049, 3840, 5000, 8192, 16384};

	@autoreleasepool {
		table = argc == 2 && !strcmp(argv[1], "table");
		id<MTLDevice> dev = table || (argc == 2 && !strcmp(argv[1], "check")) ? MTLCreateSystemDefaultDevice() : nil;

		if (!dev) {
			fprintf(stderr, "usage: tex-sizes check|table, on a Mac with Metal\n");
			return 2;
		}
		for (unsigned i = 0; i < sizeof(formats) / 4; i++)
			for (unsigned s = 0; s < sizeof(few) / 8; s++)
				forms(dev, formats[i], few[s][0], few[s][1]);
		for (unsigned i = 0; i < sizeof(classes) / 4; i++)
			for (unsigned a = 0; a < sizeof(sides) / 4; a++)
				for (unsigned b = 0; b < sizeof(sides) / 4; b++)
					forms(dev, classes[i], sides[a], sides[b]);
		fprintf(stderr, "%s: %llu textures, %llu not Metal's number, %llu larger than reported or aligned wider\n",
			dev.name.UTF8String, (unsigned long long)asked, (unsigned long long)other, (unsigned long long)small);
	}
	return other || small;
}
