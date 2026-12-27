// SPDX-License-Identifier: MIT
// Exact WickedEngine root signature (12 root DWORDs b999, root CBVs b0/b1/b2,
// overlapping offset-0 unbounded SRV/UAV spaces) + large-FirstElement bindless
// vertex pulling + ExecuteIndirect (DrawIndexed, Constant+DrawIndexed, Dispatch,
// count buffers) + Append/Consume/Counter buffers + root packing.

#define WICKED_RS \
	"RootFlags(ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT), " \
	"RootConstants(num32BitConstants=12, b999), " \
	"CBV(b0), " \
	"CBV(b1), " \
	"CBV(b2), " \
	"DescriptorTable(" \
		"CBV(b3, numDescriptors=11, flags=DATA_STATIC_WHILE_SET_AT_EXECUTE), " \
		"SRV(t0, numDescriptors=16, flags=DESCRIPTORS_VOLATILE | DATA_STATIC_WHILE_SET_AT_EXECUTE), " \
		"UAV(u0, numDescriptors=16, flags=DESCRIPTORS_VOLATILE | DATA_STATIC_WHILE_SET_AT_EXECUTE)" \
	"), " \
	"DescriptorTable(" \
		"Sampler(s0, offset=0, numDescriptors=8, flags=DESCRIPTORS_VOLATILE)" \
	"), " \
	"DescriptorTable(" \
		"Sampler(s0, space=1, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE)" \
	"), " \
	"DescriptorTable(" \
		"SRV(t0, space=2, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=3, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=4, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=5, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=6, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=7, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=100, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=101, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR), " \
	"StaticSampler(s103, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT)"

cbuffer PushB999 : register(b999)
{
	uint p_d0;  // instance_offset / indirect constant slot 0
	uint p_d1;  // raw_instances_srv
	uint p_d2;  // ib_reorder_srv (Buffer<uint>)
	uint p_d3;  // vb_pos_f4_srv (Buffer<float4>)
	uint p_d4;  // vb_pos_u16_srv (Buffer<float4> UNORM16)
	uint p_d5;  // geom_u4_srv (Buffer<uint4>)
	uint p_d6;  // xform_struct_srv (StructuredBuffer<XformRow>)
	uint p_d7;  // mode
	uint p_d8;  // packed half2 (exp, bright)
	uint p_d9;  // packed half2 (contrast, sat)
	uint p_d10; // flags_hdr
	uint p_d11; // extra
};

cbuffer FrameCB : register(b0)
{
	float4 cb0_bias;
	uint4  cb0_tag;
};

cbuffer CameraCB : register(b1)
{
	float4 cb1_scale;
	uint4  cb1_tag;
};

cbuffer ShaderCB : register(b2)
{
	float4 cb2_tint;
	uint4  cb2_tag;
};

cbuffer TableCB3 : register(b3)
{
	uint4 cb3_val;
};

struct XformRow
{
	float4 row0;
	float4 row1;
};

ByteAddressBuffer          bind_raw[]    : register(t0, space2);
Buffer<uint>               bind_u1[]     : register(t0, space3);
Buffer<float4>             bind_f4[]     : register(t0, space4);
Buffer<float4>             bind_u16_f4[] : register(t0, space5);
Buffer<uint4>              bind_u4[]     : register(t0, space6);
StructuredBuffer<XformRow> bind_xf[]     : register(t0, space7);
RWByteAddressBuffer        bind_rwraw[]  : register(u0, space100);
RWTexture2D<float4>        bind_rwtex[]  : register(u0, space101);

StructuredBuffer<uint>     t_direct_u    : register(t0);
RWByteAddressBuffer        u_direct_raw  : register(u0);
RWStructuredBuffer<uint>   u_direct_u1   : register(u1);

struct PullVSOut
{
	float4 pos : SV_Position;
	float4 col : COLOR0;
};

[RootSignature(WICKED_RS)]
PullVSOut vs_pull(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
	PullVSOut o;
	// Pull instance pointer from raw ByteAddressBuffer at push offset p_d0
	uint inst_idx = bind_raw[p_d1].Load(p_d0 + iid * 4u);
	// Optional provoking index reorder via Buffer<uint>
	uint v = ((p_d7 & 1u) != 0u) ? bind_u1[p_d2][vid] : vid;

	float4 pos_raw;
	if ((p_d7 & 2u) != 0u) {
		// UNORM16 mapped [0,1] -> [-1,1]
		pos_raw = bind_u16_f4[p_d4][v] * 2.0 - 1.0;
	} else {
		pos_raw = bind_f4[p_d3][v];
	}

	// Transform from StructuredBuffer<XformRow> indexed by inst_idx
	XformRow xf = bind_xf[p_d6][inst_idx];
	float2 xy;
	xy.x = dot(float4(pos_raw.xy, 0.0, 1.0), xf.row0);
	xy.y = dot(float4(pos_raw.xy, 0.0, 1.0), xf.row1);
	xy = xy * cb1_scale.xy + cb0_bias.xy;

	// Metadata color from Buffer<uint4>
	uint4 meta = bind_u4[p_d5][inst_idx];
	float4 col = float4((float)meta.x / 255.0, (float)meta.y / 255.0, (float)meta.z / 255.0, 1.0);
	col.rgb *= cb2_tint.rgb;

	o.pos = float4(xy, 0.5, 1.0);
	o.col = col;
	return o;
}

[RootSignature(WICKED_RS)]
float4 ps_pull(PullVSOut i) : SV_Target
{
	return i.col;
}

// Verify 12 root DWORDs b999 + unpacked half4 + root CBVs b0/b1/b2 + table b3/t0/u0
[RootSignature(WICKED_RS)]
[numthreads(1, 1, 1)]
void cs_root_pack(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x != 0)
		return;
	uint base = p_d11 * 64u;
	u_direct_raw.Store(base + 0u,  p_d0);
	u_direct_raw.Store(base + 4u,  p_d1);
	u_direct_raw.Store(base + 8u,  p_d2);
	u_direct_raw.Store(base + 12u, p_d3);
	u_direct_raw.Store(base + 16u, p_d4);
	u_direct_raw.Store(base + 20u, p_d5);
	u_direct_raw.Store(base + 24u, p_d6);
	u_direct_raw.Store(base + 28u, p_d7);

	float h0 = f16tof32(p_d8 & 0xFFFFu);
	float h1 = f16tof32(p_d8 >> 16u);
	float h2 = f16tof32(p_d9 & 0xFFFFu);
	float h3 = f16tof32(p_d9 >> 16u);
	float hc = f16tof32(p_d10 >> 16u);
	u_direct_raw.Store(base + 32u, asuint(h0));
	u_direct_raw.Store(base + 36u, asuint(h1));
	u_direct_raw.Store(base + 40u, asuint(h2));
	u_direct_raw.Store(base + 44u, asuint(h3));
	u_direct_raw.Store(base + 48u, p_d10 & 0xFFFFu);
	u_direct_raw.Store(base + 52u, asuint(hc));
	u_direct_raw.Store(base + 56u, cb0_tag.x ^ cb1_tag.x ^ cb2_tag.x ^ cb3_val.x);
	u_direct_raw.Store(base + 60u, t_direct_u[0]);
}

// Generate ExecuteIndirect arguments + GPU CountBuffer (DrawIndexed, Constant+DrawIndexed, Dispatch)
[RootSignature(WICKED_RS)]
[numthreads(1, 1, 1)]
void cs_gen_indirect(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x != 0)
		return;
	// u_direct_raw:
	//   [0..79]    4 x DrawIndexedArgs (20 bytes each); count at [256] = 2
	//   [512..607] 4 x (1 root const + DrawIndexedArgs = 24 bytes each); count at [768] = 2
	//   [1024..1071] 4 x DispatchArgs (12 bytes each); count at [1280] = 3
	// DrawIndexed #0: 6 indices, 1 inst, startIdx=0, baseVtx=0, startInst=0
	u_direct_raw.Store4(0u,  uint4(6, 1, 0, 0)); u_direct_raw.Store(16u, 0);
	// DrawIndexed #1: 6 indices, 1 inst, startIdx=0, baseVtx=0, startInst=1
	u_direct_raw.Store4(20u, uint4(6, 1, 0, 0)); u_direct_raw.Store(36u, 1);
	// Poisoned #2, #3 (must NOT draw because count=2!)
	u_direct_raw.Store4(40u, uint4(6, 1, 0, 0)); u_direct_raw.Store(56u, 2);
	u_direct_raw.Store4(60u, uint4(6, 1, 0, 0)); u_direct_raw.Store(76u, 3);
	u_direct_raw.Store(256u, 2u);

	// Constant(p_d0 = byte offset into raw inst buf) + DrawIndexed
	u_direct_raw.Store(512u, 8u);   u_direct_raw.Store4(516u, uint4(6, 1, 0, 0)); u_direct_raw.Store(532u, 0);
	u_direct_raw.Store(536u, 12u);  u_direct_raw.Store4(540u, uint4(6, 1, 0, 0)); u_direct_raw.Store(556u, 0);
	// Poisoned #2 (must NOT draw!)
	u_direct_raw.Store(560u, 16u);  u_direct_raw.Store4(564u, uint4(6, 1, 0, 0)); u_direct_raw.Store(580u, 0);
	u_direct_raw.Store(768u, 2u);

	// Indirect Dispatch args accumulated via InterlockedAdd (like visibility_resolveCS!)
	u_direct_raw.Store3(1024u, uint3(0, 1, 1));
	u_direct_raw.Store3(1036u, uint3(2, 1, 1));
	u_direct_raw.Store3(1048u, uint3(1, 2, 1));
	u_direct_raw.Store3(1060u, uint3(9, 9, 1)); // poisoned #3!
	uint dummy = 0;
	u_direct_raw.InterlockedAdd(1024u, 3u, dummy);
	u_direct_raw.Store(1280u, 3u);
}

[RootSignature(WICKED_RS)]
[numthreads(8, 1, 1)]
void cs_ind_worker(uint3 DTid : SV_DispatchThreadID, uint3 Gid : SV_GroupID)
{
	uint slot = Gid.y * 16u + Gid.x;
	uint prev = 0;
	u_direct_raw.InterlockedAdd(slot * 4u, 1u, prev);
	// Also record total thread invocations at byte 256
	u_direct_raw.InterlockedAdd(256u, 1u, prev);
}

// Separate simple RS for Append/Consume/Counter buffers
#define COUNTER_RS \
	"RootConstants(num32BitConstants=4, b0), " \
	"DescriptorTable(" \
		"UAV(u0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	")"

cbuffer CntPush : register(b0) { uint c_n; uint c_base; uint c_r2; uint c_r3; };
AppendStructuredBuffer<uint>  u_append  : register(u0);
ConsumeStructuredBuffer<uint> u_consume : register(u1);
RWStructuredBuffer<uint>      u_counter : register(u2);
RWByteAddressBuffer           u_cres    : register(u3);

[RootSignature(COUNTER_RS)]
[numthreads(64, 1, 1)]
void cs_append_items(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= c_n)
		return;
	// Append only even indices -> c_n/2 items appended
	if ((DTid.x & 1u) == 0u)
		u_append.Append(DTid.x * 3u + 7u);
	// Also test explicit IncrementCounter on u_counter
	if ((DTid.x % 4u) == 0u) {
		uint idx = u_counter.IncrementCounter();
		u_counter[idx] = DTid.x + 100u;
	}
}

[RootSignature(COUNTER_RS)]
[numthreads(64, 1, 1)]
void cs_consume_items(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= c_n)
		return;
	uint val = u_consume.Consume();
	uint dummy = 0;
	u_cres.InterlockedAdd(0u, val, dummy);
	u_cres.InterlockedAdd(4u, 1u, dummy);
}

groupshared uint g_meshlet_base;
[RootSignature(COUNTER_RS)]
[numthreads(64, 1, 1)]
void cs_meshlet_counter(uint3 Gid : SV_GroupID, uint gi : SV_GroupIndex)
{
	// Exact meshlet_prepareCS.hlsl pattern: lane 0 InterlockedAdd -> groupshared -> scatter
	uint count = (Gid.x + 1u) * 4u;
	if (gi == 0)
		u_cres.InterlockedAdd(8u, count, g_meshlet_base);
	GroupMemoryBarrierWithGroupSync();
	if (gi < count)
		u_cres.Store(64u + (g_meshlet_base + gi) * 4u, (Gid.x << 16u) | gi);
}
