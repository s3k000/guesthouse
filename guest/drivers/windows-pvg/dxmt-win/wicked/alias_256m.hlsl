// SPDX-License-Identifier: MIT
// Group 1 shaders: 256 MiB placed parent buffer with 64 KiB placed aliases at
// offset 0 (start) and 64 MiB (middle), testing every access path:
//   - Root CBV, Root SRV, Root UAV
//   - Descriptor-table Raw, Structured, and Typed (R32_UINT, R16_UINT,
//     R32G32B32A32_FLOAT, R16G16B16A16_UNORM) SRV & UAV at large FirstElement
//   - Input-Assembler Vertex Buffer View (whole 256 MiB parent + sub-VA)
//   - ExecuteIndirect (DISPATCH and DRAW_INDEXED) with args inside parent.

#define ALIAS_CS_RS \
	"RootConstants(num32BitConstants=8, b1), " \
	"CBV(b0), " \
	"SRV(t0), " \
	"UAV(u0), " \
	"DescriptorTable(" \
		"SRV(t1, numDescriptors=6, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u1, numDescriptors=5, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	")"

#define ALIAS_BL_RS \
	"RootConstants(num32BitConstants=8, b1), " \
	"DescriptorTable(" \
		"SRV(t0, space=3, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=4, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=11, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=200, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=101, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=102, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=109, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=110, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	")"

#define ALIAS_GFX_RS \
	"RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), " \
	"RootConstants(num32BitConstants=8, b1), " \
	"CBV(b0)"

cbuffer CsPush : register(b1)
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

cbuffer RootCB : register(b0)
{
	uint4 cb_v0;
	uint4 cb_v1;
	float4 cb_tint;
};

ByteAddressBuffer       r_srv    : register(t0);
RWByteAddressBuffer     r_uav    : register(u0);

ByteAddressBuffer       t_raw    : register(t1);
StructuredBuffer<uint4> t_struct : register(t2);
Buffer<uint>            t_u32    : register(t3);
Buffer<uint>            t_u16    : register(t4);
Buffer<float4>          t_f4     : register(t5);
Buffer<float4>          t_un16   : register(t6);

RWByteAddressBuffer       u_raw    : register(u1);
RWStructuredBuffer<uint4> u_struct : register(u2);
RWBuffer<uint>            u_u32    : register(u3);
RWBuffer<float4>          u_f4     : register(u4);
RWByteAddressBuffer       u_out    : register(u5);

// Read Root CBV (b0) and Root SRV (t0) at offset p0*32 in u_out.
[RootSignature(ALIAS_CS_RS)]
[numthreads(1, 1, 1)]
void cs_alias_root_read(uint3 DTid : SV_DispatchThreadID)
{
	uint off = p0 * 32u;
	u_out.Store4(off + 0u, cb_v0);
	u_out.Store4(off + 16u, r_srv.Load4(p1));
}

// Write uint4(p1,p2,p3,p4) through Root UAV (u0) at byte offset p0.
[RootSignature(ALIAS_CS_RS)]
[numthreads(1, 1, 1)]
void cs_alias_root_write(uint3 DTid : SV_DispatchThreadID)
{
	r_uav.Store4(p0, uint4(p1, p2, p3, p4));
}

// Read descriptor-table raw, structured, and typed Buffer<T> SRVs at large FirstElement.
// Writes 16 uints (64 bytes) to u_out at p0 * 64:
//   [0]      t_raw.Load(0)
//   [1..4]   t_struct[0].xyzw
//   [5]      t_u32[0]
//   [6]      t_u16[0]
//   [7]      t_u16[1]
//   [8..11]  asuint(t_f4[0])
//   [12..15] asuint(t_un16[0])
[RootSignature(ALIAS_CS_RS)]
[numthreads(1, 1, 1)]
void cs_alias_desc_srv(uint3 DTid : SV_DispatchThreadID)
{
	uint off = p0 * 64u;
	uint raw0 = t_raw.Load(0u);
	uint4 st0 = t_struct[0u];
	uint u32_0 = t_u32[0u];
	uint u16_0 = t_u16[0u];
	uint u16_1 = t_u16[1u];
	float4 f4_0 = t_f4[0u];
	float4 un_0 = t_un16[0u];

	u_out.Store4(off + 0u,  uint4(raw0, st0.x, st0.y, st0.z));
	u_out.Store4(off + 16u, uint4(st0.w, u32_0, u16_0, u16_1));
	u_out.Store4(off + 32u, asuint(f4_0));
	u_out.Store4(off + 48u, asuint(un_0));
}

// Write descriptor-table raw, structured, and typed RWBuffer<T> UAVs at large FirstElement.
[RootSignature(ALIAS_CS_RS)]
[numthreads(1, 1, 1)]
void cs_alias_desc_uav(uint3 DTid : SV_DispatchThreadID)
{
	u_raw.Store(0u, p1);
	u_struct[0u] = uint4(p2, p2 + 1u, p2 + 2u, p2 + 3u);
	u_u32[0u] = p3;
	u_f4[0u] = float4(asfloat(p4), asfloat(p5), asfloat(p6), asfloat(p7));
}

// Indirect-dispatch worker: accumulates p1 into u_out at byte offset p0.
[RootSignature(ALIAS_CS_RS)]
[numthreads(1, 1, 1)]
void cs_alias_ind_dispatch(uint3 DTid : SV_DispatchThreadID)
{
	uint prev;
	u_out.InterlockedAdd(p0, p1, prev);
}

// Graphics IA vertex buffer + root CBV test.
ByteAddressBuffer         bl_raw[]    : register(t0, space3);
Buffer<uint>              bl_u32[]    : register(t0, space4);
Buffer<float4>            bl_f4[]     : register(t0, space11);
StructuredBuffer<uint4>   bl_struct[] : register(t0, space200);
RWByteAddressBuffer       bl_uraw[]   : register(u0, space101);
RWBuffer<uint>            bl_uu32[]   : register(u0, space102);
RWBuffer<float4>          bl_uf4[]    : register(u0, space109);
RWStructuredBuffer<uint4> bl_ustruct[]: register(u0, space110);

// Unbounded bindless SRV read of the 256 MiB parent buffer at large FirstElement.
// p0=out_slot, p1=out_uav_idx, p2=raw_idx, p3=struct_idx, p4=u32_idx, p5=u16_idx, p6=f4_idx, p7=un16_idx
[RootSignature(ALIAS_BL_RS)]
[numthreads(1, 1, 1)]
void cs_alias_bindless_srv(uint3 DTid : SV_DispatchThreadID)
{
	uint off = p0 * 64u;
	uint raw0  = bl_raw[NonUniformResourceIndex(p2)].Load(0u);
	uint4 st0  = bl_struct[NonUniformResourceIndex(p3)][0u];
	uint u32_0 = bl_u32[NonUniformResourceIndex(p4)][0u];
	uint u16_0 = bl_u32[NonUniformResourceIndex(p5)][0u];
	uint u16_1 = bl_u32[NonUniformResourceIndex(p5)][1u];
	float4 f4_0 = bl_f4[NonUniformResourceIndex(p6)][0u];
	float4 un_0 = bl_f4[NonUniformResourceIndex(p7)][0u];

	RWByteAddressBuffer dst = bl_uraw[NonUniformResourceIndex(p1)];
	dst.Store4(off + 0u,  uint4(raw0, st0.x, st0.y, st0.z));
	dst.Store4(off + 16u, uint4(st0.w, u32_0, u16_0, u16_1));
	dst.Store4(off + 32u, asuint(f4_0));
	dst.Store4(off + 48u, asuint(un_0));
}

// Unbounded bindless UAV write into the 256 MiB parent buffer at large FirstElement.
// p0=uraw_idx, p1=ustruct_idx, p2=uu32_idx, p3=uf4_idx, p4=magic_base
[RootSignature(ALIAS_BL_RS)]
[numthreads(1, 1, 1)]
void cs_alias_bindless_uav(uint3 DTid : SV_DispatchThreadID)
{
	bl_uraw[NonUniformResourceIndex(p0)].Store(0u, p4);
	bl_ustruct[NonUniformResourceIndex(p1)][0u] = uint4(p4 + 1u, p4 + 2u, p4 + 3u, p4 + 4u);
	bl_uu32[NonUniformResourceIndex(p2)][0u] = p4 + 5u;
	bl_uf4[NonUniformResourceIndex(p3)][0u] = float4((float)(p4 & 255u) / 255.0, 0.25, 0.50, 0.75);
}

struct VBIn
{
	float4 pos : POSITION;
	float4 col : COLOR;
};

struct VBOut
{
	float4 pos : SV_Position;
	float4 col : COLOR;
};

[RootSignature(ALIAS_GFX_RS)]
VBOut vs_alias_vb(VBIn i)
{
	VBOut o;
	o.pos = i.pos;
	o.col = i.col * cb_tint;
	return o;
}

[RootSignature(ALIAS_GFX_RS)]
float4 ps_alias_vb(VBOut i) : SV_Target
{
	return i.col;
}
