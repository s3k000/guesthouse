// SPDX-License-Identifier: MIT
// Group 3 shaders: Many bindless BC textures (BC1, BC1_SRGB, BC3, BC4, BC5, BC7)
// with mipmaps sampled via SampleGrad and SampleLevel, TextureCubeArray + TextureCube
// with mipmaps, and placed texture aliasing over memory previously used by another texture.

#define half  min16float
#define half4 min16float4

#define WK_BC_RS \
	"RootConstants(num32BitConstants=12, b999), " \
	"CBV(b0), " \
	"DescriptorTable(" \
		"SRV(t0, numDescriptors=8, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"DescriptorTable(" \
		"SRV(t0, space=2,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=16, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=17, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=24, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR), " \
	"StaticSampler(s103, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT), " \
	"StaticSampler(s106, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_ANISOTROPIC, maxAnisotropy=16)"

cbuffer PushBC : register(b999)
{
	uint p0; // base BC SRV index / placed tex index
	uint p1; // cubeArray SRV index / pattern id
	uint p2; // cube SRV index / face id
	uint p3; // bc1_copy SRV index / mip id
	uint p4; // strip x0
	uint p5; // strip x1
	uint p6; // extra
	uint p7;
	uint p8;
	uint p9;
	uint p10;
	uint p11;
};

cbuffer InfoCB : register(b0)
{
	uint4 c_bc_idx[6]; // 24 bindless texture indices (4 each: BC1, BC1_sRGB, BC3, BC4, BC5, BC7)
};

RWTexture2D<float4> u_out0 : register(u0);
RWByteAddressBuffer u_rb   : register(u1);

SamplerState s_lin_clamp   : register(s100);
SamplerState s_pt_clamp    : register(s103);
SamplerState s_aniso_clamp : register(s106);

Texture2D<float4>      bindless_tex_f4[]       : register(t0, space2);
TextureCube<half4>     bindless_cube_h4[]      : register(t0, space16);
TextureCubeArray       bindless_cubearray_f4[] : register(t0, space17);
Texture2D<half4>       bindless_tex_h4[]       : register(t0, space24);

static float3 face_dir(uint face, float2 uv)
{
	float2 s = uv * 2.0 - 1.0;
	s.y = -s.y;
	if (face == 0u) return normalize(float3( 1.0,  s.y, -s.x));
	if (face == 1u) return normalize(float3(-1.0,  s.y,  s.x));
	if (face == 2u) return normalize(float3( s.x,  1.0, -s.y));
	if (face == 3u) return normalize(float3( s.x, -1.0,  s.y));
	if (face == 4u) return normalize(float3( s.x,  s.y,  1.0));
	return normalize(float3(-s.x,  s.y, -1.0));
}

static uint get_bc_idx(uint k)
{
	uint4 v = c_bc_idx[k >> 2u];
	uint lane = k & 3u;
	if (lane == 0u) return v.x;
	if (lane == 1u) return v.y;
	if (lane == 2u) return v.z;
	return v.w;
}

static float4 sample_bc_fmt(uint k, float2 uv, float lod, bool use_grad)
{
	uint idx = get_bc_idx(k);
	uint grp = k >> 2u; // 0:BC1, 1:BC1_sRGB, 2:BC3, 3:BC4, 4:BC5, 5:BC7
	float scale = exp2(lod) / 32.0; // texture size = 32x32
	float2 dx = float2(scale, 0.0);
	float2 dy = float2(0.0, scale);
	float4 c;

	if (grp < 4u) {
		Texture2D<half4> tx = bindless_tex_h4[NonUniformResourceIndex(idx)];
		if (use_grad) {
			c = (grp == 2u) ? float4(tx.SampleGrad(s_aniso_clamp, uv, dx, dy))
					: float4(tx.SampleGrad(s_lin_clamp, uv, dx, dy));
		} else {
			c = float4(tx.SampleLevel(s_lin_clamp, uv, lod));
		}
	} else {
		Texture2D<float4> tx = bindless_tex_f4[NonUniformResourceIndex(idx)];
		if (use_grad) {
			c = (grp == 5u) ? tx.SampleGrad(s_aniso_clamp, uv, dx, dy)
					: tx.SampleGrad(s_lin_clamp, uv, dx, dy);
		} else {
			c = tx.SampleLevel(s_lin_clamp, uv, lod);
		}
	}

	if (grp == 2u) {
		// BC3: modulate RGB by alpha so alpha errors are visible
		return float4(c.rgb * (0.25 + 0.75 * c.a), 1.0);
	}
	if (grp == 3u) {
		// BC4: single channel R
		return float4(c.r, c.r * 0.5, 1.0 - c.r, 1.0);
	}
	if (grp == 4u) {
		// BC5: RG normal channels
		return float4(c.r, c.g, 0.5, 1.0);
	}
	return float4(c.rgb, 1.0);
}

struct BCFSOut
{
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
};

[RootSignature(WK_BC_RS)]
BCFSOut vs_bc_fs(uint vid : SV_VertexID)
{
	static const float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
	BCFSOut o;
	o.pos = float4(p[vid], 0.0, 1.0);
	o.uv = float2(p[vid].x * 0.5 + 0.5, 0.5 - p[vid].y * 0.5);
	return o;
}

// Top half (y = 0..31): 24 BC textures (SampleLevel left, SampleGrad right) + CubeArray + Cube
[RootSignature(WK_BC_RS)]
float4 ps_bc_grid(BCFSOut i) : SV_Target
{
	uint2 px = uint2(i.pos.xy);
	if (px.y >= 32u)
		discard;

	if (px.y < 24u) {
		uint row = px.y / 8u;     // 0..2
		uint col = px.x / 8u;     // 0..7
		uint k = row * 8u + col;  // 0..23
		uint lx = px.x & 7u;
		uint ly = px.y & 7u;
		bool use_grad = (lx >= 4u);
		// Test mips 0..3 based on texture sub-index (col&3) and top/bottom sub-half
		float lod = (float)((col & 3u) + ((ly >= 4u) ? 1u : 0u));
		if (lod > 4.0) lod = 4.0;
		return sample_bc_fmt(k, float2(0.5, 0.5), lod, use_grad);
	}

	// Row 3 (y = 24..31): CubeArray (x = 0..47: 12 faces = 2 cubes x 6 faces, 4 px each)
	// and Cube<half4> (x = 48..59: 6 faces, 2 px each) + raw-copy BC1 (x = 60..63).
	uint ly = px.y - 24u;
	float lod = (ly < 3u) ? 0.0 : ((ly < 6u) ? 1.0 : 2.0);
	if (px.x < 48u) {
		uint slot = px.x / 4u; // 0..11
		uint cube = slot / 6u; // 0..1
		uint face = slot % 6u; // 0..5
		float3 d = face_dir(face, float2(0.5, 0.5));
		float4 c = bindless_cubearray_f4[NonUniformResourceIndex(p1)].SampleLevel(s_lin_clamp, float4(d, (float)cube), lod);
		return float4(c.rgb, 1.0);
	}
	if (px.x < 60u) {
		uint face = (px.x - 48u) / 2u; // 0..5
		float3 d = face_dir(face, float2(0.5, 0.5));
		half4 c = bindless_cube_h4[NonUniformResourceIndex(p2)].SampleLevel(s_lin_clamp, d, lod);
		return float4(float3(c.rgb), 1.0);
	}
	// x = 60..63: BC1 texture populated via CopyTextureRegion from R32G32_UINT raw blocks
	float4 bcc = bindless_tex_f4[NonUniformResourceIndex(p3)].SampleLevel(s_lin_clamp, float2(0.5, 0.5), 0.0);
	return float4(bcc.rgb, 1.0);
}

// Compute shader probing all 24 BC textures (SampleLevel & SampleGrad at mip 0..3),
// CubeArray (2 cubes x 6 faces x mips 0,1,2), Cube (6 faces x mips 0,1,2), and raw-copy BC1.
// Writes exact float4 results to u_rb for strict CPU numerical verification:
//   [0..23]   24 BC SampleLevel (lod = k & 3)
//   [24..47]  24 BC SampleGrad  (lod = k & 3)
//   [48..83]  CubeArray: 2 cubes x 6 faces x 3 mips = 36 entries
//   [84..101] Cube:      6 faces x 3 mips = 18 entries
//   [102]     Raw-copy BC1 mip 0
[RootSignature(WK_BC_RS)]
[numthreads(1, 1, 1)]
void cs_bc_probe(uint3 DTid : SV_DispatchThreadID)
{
	uint k;
	for (k = 0u; k < 24u; k++) {
		float lod = (float)(k & 3u);
		float4 a = sample_bc_fmt(k, float2(0.5, 0.5), lod, false);
		float4 b = sample_bc_fmt(k, float2(0.5, 0.5), lod, true);
		u_rb.Store4(k * 16u, asuint(a));
		u_rb.Store4((24u + k) * 16u, asuint(b));
	}
	uint idx = 48u;
	for (uint cube = 0u; cube < 2u; cube++) {
		for (uint face = 0u; face < 6u; face++) {
			float3 d = face_dir(face, float2(0.5, 0.5));
			for (uint m = 0u; m < 3u; m++) {
				float4 c = bindless_cubearray_f4[NonUniformResourceIndex(p1)].SampleLevel(s_lin_clamp, float4(d, (float)cube), (float)m);
				u_rb.Store4(idx * 16u, asuint(c));
				idx++;
			}
		}
	}
	for (uint f = 0u; f < 6u; f++) {
		float3 d = face_dir(f, float2(0.5, 0.5));
		for (uint m = 0u; m < 3u; m++) {
			half4 c = bindless_cube_h4[NonUniformResourceIndex(p2)].SampleLevel(s_lin_clamp, d, (float)m);
			u_rb.Store4(idx * 16u, asuint(float4(c)));
			idx++;
		}
	}
	float4 bcc = bindless_tex_f4[NonUniformResourceIndex(p3)].SampleLevel(s_lin_clamp, float2(0.5, 0.5), 0.0);
	u_rb.Store4(idx * 16u, asuint(bcc));
	idx++;
	// [103..108] 6 faces of BC6H_UF16 TextureCube populated via R32G32B32A32_UINT CopyTextureRegion
	for (uint f6 = 0u; f6 < 6u; f6++) {
		float3 d6 = face_dir(f6, float2(0.5, 0.5));
		half4 c6 = bindless_cube_h4[NonUniformResourceIndex(p6)].SampleLevel(s_lin_clamp, d6, 0.0);
		u_rb.Store4(idx * 16u, asuint(float4(c6)));
		idx++;
	}
	// [109] GetDimensions on bindless TextureCube<half4> and TextureCubeArray
	uint cw = 0u, ch = 0u, cmips = 0u, caw = 0u, cah = 0u, cae = 0u, camips = 0u;
	bindless_cube_h4[NonUniformResourceIndex(p2)].GetDimensions(0u, cw, ch, cmips);
	bindless_cubearray_f4[NonUniformResourceIndex(p1)].GetDimensions(0u, caw, cah, cae, camips);
	u_rb.Store4(idx * 16u, uint4(cw, cmips, cae, camips));
}

// Fill a placed texture via UAV with deterministic pattern p1
[RootSignature(WK_BC_RS)]
[numthreads(8, 8, 1)]
void cs_alias_tex_fill(uint3 DTid : SV_DispatchThreadID)
{
	uint w = p2;
	if (DTid.x >= w || DTid.y >= w)
		return;
	float u = ((float)DTid.x + 0.5) / (float)w;
	float v = ((float)DTid.y + 0.5) / (float)w;
	float4 c = float4(0.0, 0.0, 0.0, 1.0);
	if (p1 == 0u)      c = float4(0.90, 0.15 + 0.30 * u, 0.10 + 0.20 * v, 1.0); // red-ish
	else if (p1 == 1u) c = float4(0.10 + 0.20 * v, 0.85, 0.15 + 0.30 * u, 1.0); // green-ish
	else if (p1 == 2u) c = float4(0.12 + 0.25 * u, 0.20 + 0.25 * v, 0.92, 1.0); // blue-ish
	else if (p1 == 3u) c = float4(0.92, 0.80 - 0.20 * v, 0.12 + 0.20 * u, 1.0); // yellow-ish
	else               c = float4(0.82, 0.15 + 0.20 * u, 0.88 - 0.15 * v, 1.0); // magenta-ish
	u_out0[DTid.xy] = c;
}

// Sample placed texture p0 into bottom-half strip x in [p4, p5), y in [32, 64)
[RootSignature(WK_BC_RS)]
float4 ps_alias_tex_sample(BCFSOut i) : SV_Target
{
	uint2 px = uint2(i.pos.xy);
	if (px.y < 32u || px.x < p4 || px.x >= p5)
		discard;
	float2 uv = float2(((float)(px.x - p4) + 0.5) / (float)(p5 - p4),
			   ((float)(px.y - 32u) + 0.5) / 32.0);
	float4 c = bindless_tex_f4[NonUniformResourceIndex(p0)].SampleLevel(s_lin_clamp, uv, 0.0);
	return float4(c.rgb, 1.0);
}

// Render solid+distinct color into a TextureCube face (p2 = face 0..5, p3 = mip 0..3)
[RootSignature(WK_BC_RS)]
float4 ps_cube_face_fill(BCFSOut i) : SV_Target
{
	static const float3 fcol[6] = {
		float3(0.92, 0.16, 0.16), // +X red
		float3(0.16, 0.88, 0.16), // -X green
		float3(0.16, 0.32, 0.94), // +Y blue
		float3(0.92, 0.86, 0.16), // -Y yellow
		float3(0.16, 0.88, 0.88), // +Z cyan
		float3(0.90, 0.20, 0.86), // -Z magenta
	};
	float mscale = 1.0 - 0.22 * (float)p3;
	return float4(fcol[p2 % 6u] * mscale, 1.0);
}
