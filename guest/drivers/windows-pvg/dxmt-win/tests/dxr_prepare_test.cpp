// SPDX-License-Identifier: MIT
// Run the same preparation functions on CPU before testing the Metal kernels.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

using uint = uint32_t;
using ulong = unsigned long;
using uchar = unsigned char;
#define constant const
#define device
#include "../helpers/ruxn_dxr.metal"
#undef device
#undef constant

int main()
{
	static_assert(sizeof(ulong) == 8 && sizeof(RTParams) == 64 && sizeof(RTRepack) == 32);
	ulong child = 0x1234567887654321ul;
	alignas(8) uint src[32] = {}, dst[36] = {}, header[20] = {}, clone[20] = {};
	for (uint i = 0; i < 12; i++)
		src[i] = i + 1;
	src[12] = 0x7f123456;
	src[13] = 0x05876543;
	*(ulong *)(src + 14) = (ulong)&child;
	RTParams p{(ulong)header, (ulong)src, (ulong)dst, 5, 6, 4096, 2, 2, 0, 0};
	rt_prepare(p, 0);
	rt_prepare(p, 1);
	rt_prepare(p, 2);
	assert(header[0] == 5 && header[2] == 6 && header[4] == 4096 && header[6] == 2 && header[7] == 2);
	assert(header[16] == 0x876543 && !header[17]);
	const uint expected[] = {1, 5, 9, 2, 6, 10, 3, 7, 11, 4, 8, 12, 5, 127, 0x876543, 0x123456};
	assert(!memcmp(dst, expected, sizeof(expected)));
	assert(((ulong *)dst)[8] == child && ((ulong *)dst)[17] == ~0ul);
	ulong pointers[] = {0, (ulong)src};
	p.pointers = 1;
	p.src = (ulong)pointers;
	rt_prepare(p, 0);
	rt_prepare(p, 1);
	assert(((ulong *)dst)[8] == ~0ul && ((ulong *)dst)[17] == child);
	p.copy = 1;
	p.dst = (ulong)clone;
	p.src = (ulong)header;
	p.token = 7;
	rt_prepare(p, 0);
	rt_prepare(p, 1);
	assert(clone[0] == 7 && !clone[16] && clone[17] == 0x876543);
	uchar bytes[] = {1, 2, 3, 4, 5}, packed[6] = {};
	RTRepack repack{(ulong)bytes + 1, (ulong)packed, 2, 2, 2, 0};
	for (uint i = 0; i < 3; i++)
		rt_repack(repack, i);
	assert(!memcmp(packed, bytes + 1, 4) && !packed[4] && !packed[5]);
	puts("DXR GPU header, instance transposition, pointer arrays, clone and vertex repack passed");
}
