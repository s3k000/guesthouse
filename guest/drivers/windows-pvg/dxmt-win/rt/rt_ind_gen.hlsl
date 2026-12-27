// SPDX-License-Identifier: MIT
//
// Compute generators for Case 8 (rt_indirect_nested):
//   - cs_ind_gen1: writes 2 valid + 1 poisoned D3D12_DISPATCH_RAYS_DESC records + GPU count=2
//   - cs_ind_gen2: inspects Stage 1 output, writes 1 record per active quadrant + 2 poisoned + GPU count
// Root signature:
//   0: b0 GenCB (root CBV, 256 bytes)
//   1: t0 StructuredBuffer<uint> gStage1Out (root SRV)
//   2: u0 RWByteAddressBuffer gArgs (root UAV)
//   3: u1 RWByteAddressBuffer gCount (root UAV)

cbuffer GenCB : register(b0)
{
	uint2 gRgBase;     /* low/high 32-bit VA of raygen SBT array */
	uint2 gMsBase;     /* low/high 32-bit VA of miss SBT */
	uint2 gHgBase;     /* low/high 32-bit VA of hitgroup SBT */
	uint4 gDims;       /* x=w, y=h, z=sbtStride (64), w=argStride (112) */
	uint4 gSizes;      /* x=msSize, y=hgSize, z=0, w=0 */
};

StructuredBuffer<uint> gStage1Out : register(t0);
RWByteAddressBuffer gArgs : register(u0);
RWByteAddressBuffer gCount : register(u1);

static uint2 add_u64(uint2 v, uint off)
{
	uint lo = v.x + off;
	uint carry = (lo < v.x) ? 1u : 0u;
	return uint2(lo, v.y + carry);
}

static void store_dispatch_rays(uint slot, uint rgIndex, uint dispW, uint dispH)
{
	uint off = slot * gDims.w;
	uint stride = gDims.z;
	uint2 rg = add_u64(gRgBase, rgIndex * stride);
	/* D3D12_DISPATCH_RAYS_DESC layout (104 bytes, 8-byte aligned):
	 *  0: RayGenerationShaderRecord { StartAddress(8), SizeInBytes(8) }
	 * 16: MissShaderTable           { StartAddress(8), SizeInBytes(8), StrideInBytes(8) }
	 * 40: HitGroupTable             { StartAddress(8), SizeInBytes(8), StrideInBytes(8) }
	 * 64: CallableShaderTable       { 0, 0, 0 }
	 * 88: Width, Height, Depth
	 */
	gArgs.Store4(off +  0u, uint4(rg.x, rg.y, stride, 0u));
	gArgs.Store4(off + 16u, uint4(gMsBase.x, gMsBase.y, gSizes.x, 0u));
	gArgs.Store4(off + 32u, uint4(stride, 0u, gHgBase.x, gHgBase.y));
	gArgs.Store4(off + 48u, uint4(gSizes.y, 0u, stride, 0u));
	gArgs.Store4(off + 64u, uint4(0u, 0u, 0u, 0u));
	gArgs.Store4(off + 80u, uint4(0u, 0u, dispW, dispH));
	gArgs.Store2(off + 96u, uint2(1u, 0u));
}

[numthreads(1, 1, 1)]
void cs_ind_gen1(uint3 id : SV_DispatchThreadID)
{
	uint w = gDims.x, hh = gDims.y >> 1;
	store_dispatch_rays(0u, 0u, w, hh);      /* Top half */
	store_dispatch_rays(1u, 1u, w, hh);      /* Bottom half */
	store_dispatch_rays(2u, 2u, w, gDims.y); /* Poison: MUST NOT run (GPU count = 2) */
	gCount.Store(0u, 2u);
}

[numthreads(1, 1, 1)]
void cs_ind_gen2(uint3 id : SV_DispatchThreadID)
{
	uint w = gDims.x, h = gDims.y;
	uint hw = w >> 1, hh = h >> 1;
	uint emitted = 0u;

	/* Inspect each quadrant of Stage 1 output on GPU; emit a nested DispatchRays per hit quadrant */
	[loop]
	for (uint q = 0u; q < 4u; q++) {
		uint ox = (q & 1u) ? hw : 0u;
		uint oy = (q & 2u) ? hh : 0u;
		uint hits = 0u;
		[loop]
		for (uint dy = 0u; dy < hh; dy += 4u) {
			[loop]
			for (uint dx = 0u; dx < hw; dx += 4u) {
				uint p = gStage1Out[(oy + dy) * w + (ox + dx)];
				if ((p >> 24) != 0u)
					hits++;
			}
		}
		if (hits > 0u) {
			store_dispatch_rays(emitted, q, hw, hh);
			emitted++;
		}
	}
	/* Two poisoned trailing slots beyond GPU count (MUST NOT execute) */
	store_dispatch_rays(emitted, 4u, w, h);
	store_dispatch_rays(emitted + 1u, 4u, w, h);
	gCount.Store(0u, emitted);
}
