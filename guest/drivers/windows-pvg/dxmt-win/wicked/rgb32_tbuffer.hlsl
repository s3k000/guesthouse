// SPDX-License-Identifier: MIT
// Surgical repro & verification shaders for DXGI_FORMAT_R32G32B32_{FLOAT,UINT,SINT}
// typed Buffer<T> SRVs (DXGI 6/7/8):
//   - Ordinary bounded SRV & unbounded bindless DXIL range & SM 6.6 ResourceDescriptorHeap
//   - Buffer<float4> (w==1.0 in-bounds, 0.0 OOB), Buffer<float3>, Buffer<uint4>, Buffer<int4>
//   - GetDimensions() element count
//   - Nonzero FirstElement up to >200 MiB inside a 256 MiB placed backing + small placed alias
//   - Graphics VS vertex pulling so Y/Z collapse is visible in a 64x64 PPM vs WARP.

#if __SHADER_TARGET_MAJOR >= 6 && __SHADER_TARGET_MINOR >= 6
#define RGB32_SM66_RS \
	"RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), " \
	"RootConstants(num32BitConstants=8, b0), " \
	"DescriptorTable(UAV(u0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE))"

cbuffer Push66 : register(b0)
{
	uint p0;
	uint p1;
	uint p2;
	uint p3;
	uint p4;
	uint p5;
	uint p6;
	uint p7;
};

RWByteAddressBuffer u_out : register(u0);

[RootSignature(RGB32_SM66_RS)]
[numthreads(1, 1, 1)]
void cs_rgb32_sm66(uint3 DTid : SV_DispatchThreadID)
{
	uint off = p0 * 64u;
	Buffer<float4> b = ResourceDescriptorHeap[p1];
	uint dim = 0u;
	b.GetDimensions(dim);
	float4 v0 = b[0u];
	float4 v1 = b[1u];
	float4 oob = b[p4];

	u_out.Store4(off +  0u, asuint(v0));
	u_out.Store4(off + 16u, asuint(v1));
	u_out.Store4(off + 32u, asuint(oob));
	u_out.Store4(off + 48u, uint4(dim, 0u, 0u, 0u));
}

#else

#define RGB32_RS \
	"RootConstants(num32BitConstants=8, b0), " \
	"DescriptorTable(" \
		"SRV(t0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, numDescriptors=1, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"DescriptorTable(" \
		"SRV(t0, space=11, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=7,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=8,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	")"

cbuffer Push32 : register(b0)
{
	uint p0; // record slot / draw mode (0=ord, 1=bindless)
	uint p1; // bindless f4 idx
	uint p2; // bindless u4 idx / packed color
	uint p3; // bindless i4 idx
	uint p4; // oob test index
	uint p5;
	uint p6;
	uint p7;
};

Buffer<float4> ord_f4 : register(t0);
Buffer<float3> ord_f3 : register(t1);
Buffer<uint4>  ord_u4 : register(t2);
Buffer<int4>   ord_i4 : register(t3);
RWByteAddressBuffer u_out : register(u0);

Buffer<float4> bl_f4[] : register(t0, space11);
Buffer<uint4>  bl_u4[] : register(t0, space7);
Buffer<int4>   bl_i4[] : register(t0, space8);

// Ordinary bounded SRV probe: writes 160 bytes (40 uints) at p0 * 160:
//   +0   ord_f4[0] (float4)
//   +16  ord_f4[1] (float4)
//   +32  ord_f4[p4] (OOB float4)
//   +48  float4(ord_f3[0], ord_f3[1].x)
//   +64  float4(ord_f3[1].yz, 0, 0)
//   +80  ord_u4[0] (uint4)
//   +96  ord_u4[1] (uint4)
//   +112 asuint(ord_i4[0])
//   +128 asuint(ord_i4[1])
//   +144 uint4(dim_f4, dim_f3, dim_u4, dim_i4)
[RootSignature(RGB32_RS)]
[numthreads(1, 1, 1)]
void cs_rgb32_ord(uint3 DTid : SV_DispatchThreadID)
{
	uint off = p0 * 160u;
	uint df4 = 0u, df3 = 0u, du4 = 0u, di4 = 0u;
	ord_f4.GetDimensions(df4);
	ord_f3.GetDimensions(df3);
	ord_u4.GetDimensions(du4);
	ord_i4.GetDimensions(di4);

	float4 f0 = ord_f4[0u];
	float4 f1 = ord_f4[1u];
	float4 foob = ord_f4[p4];
	float3 t0 = ord_f3[0u];
	float3 t1 = ord_f3[1u];
	uint4  u0 = ord_u4[0u];
	uint4  u1 = ord_u4[1u];
	int4   i0 = ord_i4[0u];
	int4   i1 = ord_i4[1u];

	u_out.Store4(off +   0u, asuint(f0));
	u_out.Store4(off +  16u, asuint(f1));
	u_out.Store4(off +  32u, asuint(foob));
	u_out.Store4(off +  48u, asuint(float4(t0, t1.x)));
	u_out.Store4(off +  64u, asuint(float4(t1.y, t1.z, 0.0, 0.0)));
	u_out.Store4(off +  80u, u0);
	u_out.Store4(off +  96u, u1);
	u_out.Store4(off + 112u, asuint(i0));
	u_out.Store4(off + 128u, asuint(i1));
	u_out.Store4(off + 144u, uint4(df4, df3, du4, di4));
}

// Unbounded bindless DXIL range probe: writes 128 bytes (32 uints) at p0 * 128:
//   +0   bl_f4[p1][0]
//   +16  bl_f4[p1][1]
//   +32  bl_f4[p1][p4] (OOB)
//   +48  bl_u4[p2][0]
//   +64  bl_u4[p2][1]
//   +80  asuint(bl_i4[p3][0])
//   +96  asuint(bl_i4[p3][1])
//   +112 uint4(dim_f4, dim_u4, dim_i4, 0)
[RootSignature(RGB32_RS)]
[numthreads(1, 1, 1)]
void cs_rgb32_bl(uint3 DTid : SV_DispatchThreadID)
{
	uint off = p0 * 128u;
	uint df4 = 0u, du4 = 0u, di4 = 0u;
	Buffer<float4> bf = bl_f4[NonUniformResourceIndex(p1)];
	Buffer<uint4>  bu = bl_u4[NonUniformResourceIndex(p2)];
	Buffer<int4>   bi = bl_i4[NonUniformResourceIndex(p3)];

	bf.GetDimensions(df4);
	bu.GetDimensions(du4);
	bi.GetDimensions(di4);

	u_out.Store4(off +   0u, asuint(bf[0u]));
	u_out.Store4(off +  16u, asuint(bf[1u]));
	u_out.Store4(off +  32u, asuint(bf[p4]));
	u_out.Store4(off +  48u, bu[0u]);
	u_out.Store4(off +  64u, bu[1u]);
	u_out.Store4(off +  80u, asuint(bi[0u]));
	u_out.Store4(off +  96u, asuint(bi[1u]));
	u_out.Store4(off + 112u, uint4(df4, du4, di4, 0u));
}

struct R32VOut
{
	float4 pos : SV_Position;
	float4 col : COLOR;
};

[RootSignature(RGB32_RS)]
R32VOut vs_rgb32_pull(uint vid : SV_VertexID)
{
	float4 p = (p0 == 0u) ? ord_f4[vid] : bl_f4[NonUniformResourceIndex(p1)][vid];
	R32VOut o;
	o.pos = float4(p.xyz, 1.0);
	o.col = float4(
		(float)(p2 & 255u) / 255.0,
		(float)((p2 >> 8u) & 255u) / 255.0,
		(float)((p2 >> 16u) & 255u) / 255.0,
		p.w
	);
	return o;
}

[RootSignature(RGB32_RS)]
float4 ps_rgb32_pull(R32VOut i) : SV_Target
{
	// Modulate by pulled p.w (must be 1.0 for RGB32_FLOAT) so w==0 shows up dark
	return float4(i.col.rgb * i.col.a, 1.0);
}
#endif
