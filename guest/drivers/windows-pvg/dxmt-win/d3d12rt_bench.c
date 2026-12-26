// SPDX-License-Identifier: MIT
//
// DXR benchmark (d3d12rt bench):
//   - Closed procedural Cornell room + tessellated torus hero mesh (scalable
//     triangle counts) + animated dynamic sphere (refitted each frame).
//   - Fixed deterministic camera steps, warm-up excluded, 3 runs with median
//     and spread (min..max).
//   - Independent GPU timestamp brackets for:
//       AS build, AS update (BLAS refit + TLAS update), primary rays,
//       shadow rays, and 1 diffuse bounce ray.
//   - CPU record+submit time per frame and Mrays/s.

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

#define BENCH_SBT_STRIDE 64u
#define BENCH_MAX_RUNS 15

struct bench_cb {
	float cam_pos[4];
	float cam_right[4];
	float cam_up[4];
	float cam_fwd[4];
	float light_pos[4];
	float light_col[4];
	float dyn_offset[4];
	UINT width;
	UINT height;
	UINT frame_idx;
	UINT static_tri_count;
};

struct bench_mesh {
	float *verts;
	UINT *indices;
	UINT vcount;
	UINT icount;
};

static void mesh_free(struct bench_mesh *m)
{
	free(m->verts);
	free(m->indices);
	memset(m, 0, sizeof(*m));
}

static void push_quad(float *v, UINT *vc, UINT *idx, UINT *ic,
		      const float p0[3], const float p1[3], const float p2[3], const float p3[3])
{
	UINT base = *vc;
	memcpy(v + base * 3 + 0, p0, 12);
	memcpy(v + base * 3 + 3, p1, 12);
	memcpy(v + base * 3 + 6, p2, 12);
	memcpy(v + base * 3 + 9, p3, 12);
	*vc += 4;
	idx[(*ic)++] = base + 0; idx[(*ic)++] = base + 1; idx[(*ic)++] = base + 2;
	idx[(*ic)++] = base + 0; idx[(*ic)++] = base + 2; idx[(*ic)++] = base + 3;
}

/* Closed Cornell box [-2, 2] x [-1.5, 1.5] x [-2.5, 2.5] + parametric torus. */
static int build_static_scene(UINT target_tris, struct bench_mesh *m)
{
	UINT torus_tris = target_tris > 12 ? target_tris - 12 : 64;
	UINT seg_u = (UINT)ceil(sqrt((double)torus_tris * 0.5));
	if (seg_u < 8) seg_u = 8;
	UINT seg_v = seg_u;
	UINT max_v = 24 + seg_u * seg_v;
	UINT max_i = 36 + seg_u * seg_v * 6;

	memset(m, 0, sizeof(*m));
	m->verts = (float *)malloc((size_t)max_v * 3 * sizeof(float));
	m->indices = (UINT *)malloc((size_t)max_i * sizeof(UINT));
	if (!m->verts || !m->indices) {
		mesh_free(m);
		return 1;
	}
	/* 6 room walls (12 triangles): left(red), right(green), back, floor, ceiling, front */
	const float x0 = -2.0f, x1 = 2.0f, y0 = -1.5f, y1 = 1.5f, z0 = -2.5f, z1 = 2.5f;
	const float l0[3]={x0,y0,z0}, l1[3]={x0,y1,z0}, l2[3]={x0,y1,z1}, l3[3]={x0,y0,z1};
	const float r0[3]={x1,y0,z1}, r1[3]={x1,y1,z1}, r2[3]={x1,y1,z0}, r3[3]={x1,y0,z0};
	const float b0[3]={x0,y0,z1}, b1[3]={x0,y1,z1}, b2[3]={x1,y1,z1}, b3[3]={x1,y0,z1};
	const float d0[3]={x0,y0,z0}, d1[3]={x0,y0,z1}, d2[3]={x1,y0,z1}, d3[3]={x1,y0,z0};
	const float u0[3]={x0,y1,z1}, u1[3]={x0,y1,z0}, u2[3]={x1,y1,z0}, u3[3]={x1,y1,z1};
	const float f0[3]={x1,y0,z0}, f1[3]={x1,y1,z0}, f2[3]={x0,y1,z0}, f3[3]={x0,y0,z0};
	push_quad(m->verts, &m->vcount, m->indices, &m->icount, l0, l1, l2, l3);
	push_quad(m->verts, &m->vcount, m->indices, &m->icount, r0, r1, r2, r3);
	push_quad(m->verts, &m->vcount, m->indices, &m->icount, b0, b1, b2, b3);
	push_quad(m->verts, &m->vcount, m->indices, &m->icount, d0, d1, d2, d3);
	push_quad(m->verts, &m->vcount, m->indices, &m->icount, u0, u1, u2, u3);
	push_quad(m->verts, &m->vcount, m->indices, &m->icount, f0, f1, f2, f3);

	/* Hero torus centered at (-0.35, -0.30, 0.55), R=0.72, r=0.26, tilted for visual depth */
	UINT base = m->vcount;
	const float R = 0.72f, r = 0.26f, pi2 = 6.2831853f;
	for (UINT i = 0; i < seg_u; i++) {
		float a = pi2 * (float)i / (float)seg_u;
		float ca = cosf(a), sa = sinf(a);
		for (UINT j = 0; j < seg_v; j++) {
			float b = pi2 * (float)j / (float)seg_v;
			float cb = cosf(b), sb = sinf(b);
			float px = (R + r * cb) * ca;
			float py = r * sb;
			float pz = (R + r * cb) * sa;
			/* Tilt 35 deg around X */
			float ty = py * 0.819f - pz * 0.574f;
			float tz = py * 0.574f + pz * 0.819f;
			float *vp = m->verts + (size_t)(m->vcount++) * 3;
			vp[0] = px - 0.35f;
			vp[1] = ty - 0.25f;
			vp[2] = tz + 0.55f;
		}
	}
	for (UINT i = 0; i < seg_u; i++) {
		UINT ni = (i + 1) % seg_u;
		for (UINT j = 0; j < seg_v; j++) {
			UINT nj = (j + 1) % seg_v;
			UINT v00 = base + i * seg_v + j;
			UINT v10 = base + ni * seg_v + j;
			UINT v11 = base + ni * seg_v + nj;
			UINT v01 = base + i * seg_v + nj;
			m->indices[m->icount++] = v00; m->indices[m->icount++] = v10; m->indices[m->icount++] = v11;
			m->indices[m->icount++] = v00; m->indices[m->icount++] = v11; m->indices[m->icount++] = v01;
		}
	}
	return 0;
}

/* Dynamic UV sphere (~1024 tris) refitted each frame for AS update timing. */
static int build_dyn_sphere(struct bench_mesh *m, float cx, float cy, float cz, float rad)
{
	const UINT rings = 16, segs = 32;
	const float pi = 3.14159265f;

	memset(m, 0, sizeof(*m));
	m->verts = (float *)malloc((size_t)(rings + 1) * segs * 3 * sizeof(float));
	m->indices = (UINT *)malloc((size_t)rings * segs * 6 * sizeof(UINT));
	if (!m->verts || !m->indices) {
		mesh_free(m);
		return 1;
	}
	for (UINT i = 0; i <= rings; i++) {
		float theta = pi * (float)i / (float)rings;
		float st = sinf(theta), ct = cosf(theta);
		for (UINT j = 0; j < segs; j++) {
			float phi = 2.0f * pi * (float)j / (float)segs;
			float *vp = m->verts + (size_t)(m->vcount++) * 3;
			vp[0] = cx + rad * st * cosf(phi);
			vp[1] = cy + rad * ct;
			vp[2] = cz + rad * st * sinf(phi);
		}
	}
	for (UINT i = 0; i < rings; i++) {
		for (UINT j = 0; j < segs; j++) {
			UINT nj = (j + 1) % segs;
			UINT v00 = i * segs + j, v01 = i * segs + nj;
			UINT v10 = (i + 1) * segs + j, v11 = (i + 1) * segs + nj;
			m->indices[m->icount++] = v00; m->indices[m->icount++] = v10; m->indices[m->icount++] = v11;
			m->indices[m->icount++] = v00; m->indices[m->icount++] = v11; m->indices[m->icount++] = v01;
		}
	}
	return 0;
}

static void fill_bench_cb(struct bench_cb *cb, UINT w, UINT h, UINT frame, UINT static_tris, float dyn_y)
{
	/* Fixed smooth camera arc inside the closed room facing the torus & dynamic sphere */
	float t = (float)frame * 0.25f;
	float cam_x = 0.45f * sinf(t);
	float cam_y = 0.15f + 0.12f * cosf(t * 0.7f);
	float cam_z = -1.95f;
	float tx = 0.0f - cam_x, ty = -0.10f - cam_y, tz = 0.65f - cam_z;
	float inv = 1.0f / sqrtf(tx * tx + ty * ty + tz * tz);
	float fx = tx * inv, fy = ty * inv, fz = tz * inv;
	/* right = normalize(cross(up=(0,1,0), fwd)) */
	float rx = fz, ry = 0.0f, rz = -fx;
	float rinv = 1.0f / sqrtf(rx * rx + rz * rz);
	rx *= rinv; rz *= rinv;
	/* up = cross(fwd, right) */
	float ux = fy * rz - fz * ry;
	float uy = fz * rx - fx * rz;
	float uz = fx * ry - fy * rx;
	float aspect = (float)w / (float)h;
	float fov_scale = 0.58f;

	memset(cb, 0, sizeof(*cb));
	cb->cam_pos[0] = cam_x; cb->cam_pos[1] = cam_y; cb->cam_pos[2] = cam_z;
	cb->cam_fwd[0] = fx; cb->cam_fwd[1] = fy; cb->cam_fwd[2] = fz;
	cb->cam_right[0] = rx * fov_scale * aspect; cb->cam_right[1] = ry * fov_scale * aspect; cb->cam_right[2] = rz * fov_scale * aspect;
	cb->cam_up[0] = ux * fov_scale; cb->cam_up[1] = uy * fov_scale; cb->cam_up[2] = uz * fov_scale;
	cb->light_pos[0] = 0.0f; cb->light_pos[1] = 1.30f; cb->light_pos[2] = 0.20f;
	cb->light_col[0] = 2.6f; cb->light_col[1] = 2.45f; cb->light_col[2] = 2.2f;
	cb->dyn_offset[0] = 0.78f; cb->dyn_offset[1] = dyn_y; cb->dyn_offset[2] = 0.35f;
	cb->width = w;
	cb->height = h;
	cb->frame_idx = frame;
	cb->static_tri_count = static_tris;
}

static int cmp_double(const void *a, const void *b)
{
	double da = *(const double *)a, db = *(const double *)b;
	return (da > db) - (da < db);
}

static void median_spread(const double *vals, int n, double *med, double *lo, double *hi)
{
	double tmp[BENCH_MAX_RUNS];
	int k = n > BENCH_MAX_RUNS ? BENCH_MAX_RUNS : n;

	memcpy(tmp, vals, (size_t)k * sizeof(double));
	qsort(tmp, (size_t)k, sizeof(double), cmp_double);
	*lo = tmp[0];
	*hi = tmp[k - 1];
	*med = (k & 1) ? tmp[k / 2] : 0.5 * (tmp[k / 2 - 1] + tmp[k / 2]);
}

static int make_bench_rs(struct rt_ctx *c, ID3D12RootSignature **out)
{
	D3D12_ROOT_PARAMETER p[7];
	memset(p, 0, sizeof(p));
	p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[0].Descriptor.ShaderRegister = 0;
	p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[1].Descriptor.ShaderRegister = 1;
	p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[2].Descriptor.ShaderRegister = 2;
	p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p[3].Descriptor.ShaderRegister = 0;
	p[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p[4].Descriptor.ShaderRegister = 1;
	p[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p[5].Descriptor.ShaderRegister = 2;
	p[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; p[6].Descriptor.ShaderRegister = 0;
	return rt_make_rs(c, p, 7, D3D12_ROOT_SIGNATURE_FLAG_NONE, out);
}

static int fill_bench_sbt(struct rt_ctx *c, ID3D12StateObjectProperties *props,
			  const WCHAR *const *names, UINT count, ID3D12Resource **out)
{
	unsigned char *mem = (unsigned char *)calloc(count, BENCH_SBT_STRIDE);
	int rc = 1;
	if (!mem) return 1;
	for (UINT i = 0; i < count; i++) {
		void *id = ID3D12StateObjectProperties_GetShaderIdentifier(props, names[i]);
		if (!id) {
			printf("  FAIL: missing shader id %ls\n", names[i]);
			goto out;
		}
		memcpy(mem + (size_t)i * BENCH_SBT_STRIDE, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
	}
	rc = rt_upload(c, mem, (UINT64)count * BENCH_SBT_STRIDE, out);
out:
	free(mem);
	return rc;
}

static int upload_to_default(struct rt_ctx *c, const void *data, UINT64 bytes,
			     D3D12_RESOURCE_STATES final_state, ID3D12Resource **out)
{
	ID3D12Resource *stg = NULL, *dst = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	int rc = 1;

	if (rt_upload(c, data, bytes, &stg))
		return 1;
	if (rt_buf(c, &rt_default_heap, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &dst))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, dst, 0, stg, 0, bytes);
	rt_transition(cl, dst, D3D12_RESOURCE_STATE_COPY_DEST, final_state);
	if (rt_run_list(c, cl, "bench_upload_default"))
		goto out;
	*out = dst;
	dst = NULL;
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(dst);
	RT_RELEASE(stg);
	return rc;
}

static int run_bench_config(struct rt_ctx *c, UINT target_tris, UINT w, UINT h,
			    UINT warmup, UINT frames, UINT runs, FILE *txt_f, FILE *csv_f)
{
	struct bench_mesh smesh = { 0 }, dmesh = { 0 };
	ID3D12Resource *svb = NULL, *sib = NULL, *dvb = NULL, *dib = NULL, *inst_buf = NULL;
	ID3D12Resource *hit_pos = NULL, *hit_nm = NULL, *accum = NULL, *cb_buf = NULL;
	ID3D12Resource *q_rb = NULL;
	ID3D12QueryHeap *qheap = NULL;
	struct rt_as_buf sblas = { 0 }, dblas = { 0 }, tlas = { 0 };
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg0 = NULL, *rg1 = NULL, *rg2 = NULL, *ms = NULL, *hg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	double r_build[BENCH_MAX_RUNS], r_upd[BENCH_MAX_RUNS], r_pri[BENCH_MAX_RUNS];
	double r_shd[BENCH_MAX_RUNS], r_bnc[BENCH_MAX_RUNS], r_cpu[BENCH_MAX_RUNS], r_wall[BENCH_MAX_RUNS], r_mrps[BENCH_MAX_RUNS];
	double inv_freq_ms = c->env.ts_freq ? (1000.0 / (double)c->env.ts_freq) : 0.0;
	int rc = 1;

	if (runs > BENCH_MAX_RUNS) runs = BENCH_MAX_RUNS;
	if (build_static_scene(target_tris, &smesh) || build_dyn_sphere(&dmesh, 0.78f, -0.35f, 0.35f, 0.40f))
		goto out;
	UINT total_tris = smesh.icount / 3 + dmesh.icount / 3;
	UINT static_tris = smesh.icount / 3;

	/* Place static scene geometry in DEFAULT heap so GPU traversal & shading do not hit upload memory. */
	if (upload_to_default(c, smesh.verts, (UINT64)smesh.vcount * 12, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &svb) ||
	    upload_to_default(c, smesh.indices, (UINT64)smesh.icount * 4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &sib) ||
	    rt_upload(c, dmesh.verts, (UINT64)dmesh.vcount * 12, &dvb) ||
	    upload_to_default(c, dmesh.indices, (UINT64)dmesh.icount * 4, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dib))
		goto out;

	/* Geometry descs */
	D3D12_RAYTRACING_GEOMETRY_DESC g_stat, g_dyn;
	memset(&g_stat, 0, sizeof(g_stat));
	g_stat.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g_stat.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g_stat.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	g_stat.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g_stat.Triangles.IndexCount = smesh.icount;
	g_stat.Triangles.VertexCount = smesh.vcount;
	g_stat.Triangles.IndexBuffer = ID3D12Resource_GetGPUVirtualAddress(sib);
	g_stat.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(svb);
	g_stat.Triangles.VertexBuffer.StrideInBytes = 12;

	memset(&g_dyn, 0, sizeof(g_dyn));
	g_dyn.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g_dyn.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g_dyn.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	g_dyn.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g_dyn.Triangles.IndexCount = dmesh.icount;
	g_dyn.Triangles.VertexCount = dmesh.vcount;
	g_dyn.Triangles.IndexBuffer = ID3D12Resource_GetGPUVirtualAddress(dib);
	g_dyn.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(dvb);
	g_dyn.Triangles.VertexBuffer.StrideInBytes = 12;

	/* Prebuild sizes for static BLAS, dynamic BLAS, 2-instance TLAS */
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_s = { 0 }, in_d = { 0 }, in_t = { 0 };
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi_s = { 0 }, pi_d = { 0 }, pi_t = { 0 };

	in_s.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_s.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_s.NumDescs = 1; in_s.pGeometryDescs = &g_stat;
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_s, &pi_s);

	in_d.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_d.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
		     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_d.NumDescs = 1; in_d.pGeometryDescs = &g_dyn;
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_d, &pi_d);

	in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
		     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_t.NumDescs = 2;
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_t, &pi_t);

	sblas.size = RT_ALIGN(pi_s.ResultDataMaxSizeInBytes, 256);
	sblas.scratch_size = RT_ALIGN(pi_s.ScratchDataSizeInBytes, 256);
	dblas.size = RT_ALIGN(pi_d.ResultDataMaxSizeInBytes, 256);
	dblas.scratch_size = RT_ALIGN(pi_d.ScratchDataSizeInBytes > pi_d.UpdateScratchDataSizeInBytes
				      ? pi_d.ScratchDataSizeInBytes : pi_d.UpdateScratchDataSizeInBytes, 256);
	tlas.size = RT_ALIGN(pi_t.ResultDataMaxSizeInBytes, 256);
	tlas.scratch_size = RT_ALIGN(pi_t.ScratchDataSizeInBytes > pi_t.UpdateScratchDataSizeInBytes
				     ? pi_t.ScratchDataSizeInBytes : pi_t.UpdateScratchDataSizeInBytes, 256);

	if (rt_buf(c, &rt_default_heap, sblas.size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &sblas.buf) ||
	    rt_buf(c, &rt_default_heap, sblas.scratch_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &sblas.scratch) ||
	    rt_buf(c, &rt_default_heap, dblas.size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &dblas.buf) ||
	    rt_buf(c, &rt_default_heap, dblas.scratch_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &dblas.scratch) ||
	    rt_buf(c, &rt_default_heap, tlas.size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &tlas.buf) ||
	    rt_buf(c, &rt_default_heap, tlas.scratch_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &tlas.scratch))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[2];
	memset(insts, 0, sizeof(insts));
	rt_set_identity_3x4(insts[0].Transform);
	insts[0].InstanceID = 0; insts[0].InstanceMask = 0xFF;
	insts[0].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(sblas.buf);
	rt_set_identity_3x4(insts[1].Transform);
	insts[1].InstanceID = 1; insts[1].InstanceMask = 0xFF;
	insts[1].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(dblas.buf);
	if (rt_upload(c, insts, sizeof(insts), &inst_buf))
		goto out;
	in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_buf);

	/* G-buffer & accum buffers (float4 per pixel) */
	UINT64 gbuf_bytes = (UINT64)w * h * 16;
	if (rt_buf(c, &rt_default_heap, gbuf_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &hit_pos) ||
	    rt_buf(c, &rt_default_heap, gbuf_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &hit_nm) ||
	    rt_buf(c, &rt_default_heap, gbuf_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &accum) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &cb_buf))
		goto out;

	/* Timestamp query heap (8 slots per frame) */
	D3D12_QUERY_HEAP_DESC qhd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 8, 0 };
	if (FAILED(ID3D12Device_CreateQueryHeap(c->dev, &qhd, &IID_ID3D12QueryHeap, (void **)&qheap)) ||
	    rt_buf(c, &rt_readback_heap, 8 * sizeof(UINT64), D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &q_rb))
		goto out;

	/* RTPSO & SBTs */
	if (make_bench_rs(c, &rs))
		goto out;
	D3D12_EXPORT_DESC exps[8] = {
		{ L"BenchPrimaryRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchShadowRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchBounceRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchPrimaryMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchShadowMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchBounceMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchPrimaryCH", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BenchBounceCH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_bench, sizeof(rt_lib_bench) }, 8, exps };
	D3D12_HIT_GROUP_DESC hg0 = { L"HitBenchPrimary", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BenchPrimaryCH", NULL };
	D3D12_HIT_GROUP_DESC hg1 = { L"HitBenchBounce", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BenchBounceCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 32, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { rs };
	D3D12_STATE_SUBOBJECT subs[6] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg1 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 6, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props))) {
		printf("  FAIL: CreateStateObject(bench) failed\n");
		goto out;
	}
	const WCHAR *rg0_n[1] = { L"BenchPrimaryRG" };
	const WCHAR *rg1_n[1] = { L"BenchShadowRG" };
	const WCHAR *rg2_n[1] = { L"BenchBounceRG" };
	const WCHAR *ms_n[3] = { L"BenchPrimaryMiss", L"BenchShadowMiss", L"BenchBounceMiss" };
	const WCHAR *hg_n[2] = { L"HitBenchPrimary", L"HitBenchBounce" };
	if (fill_bench_sbt(c, props, rg0_n, 1, &rg0) ||
	    fill_bench_sbt(c, props, rg1_n, 1, &rg1) ||
	    fill_bench_sbt(c, props, rg2_n, 1, &rg2) ||
	    fill_bench_sbt(c, props, ms_n, 3, &ms) ||
	    fill_bench_sbt(c, props, hg_n, 2, &hg))
		goto out;

	if (FAILED(ID3D12Device_CreateCommandAllocator(c->dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
						       &IID_ID3D12CommandAllocator, (void **)&alloc)) ||
	    FAILED(ID3D12Device_CreateCommandList(c->dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
						  &IID_ID3D12GraphicsCommandList4, (void **)&cl)))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	D3D12_DISPATCH_RAYS_DESC dr_base;
	memset(&dr_base, 0, sizeof(dr_base));
	dr_base.RayGenerationShaderRecord.SizeInBytes = BENCH_SBT_STRIDE;
	dr_base.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
	dr_base.MissShaderTable.SizeInBytes = 3 * BENCH_SBT_STRIDE;
	dr_base.MissShaderTable.StrideInBytes = BENCH_SBT_STRIDE;
	dr_base.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
	dr_base.HitGroupTable.SizeInBytes = 2 * BENCH_SBT_STRIDE;
	dr_base.HitGroupTable.StrideInBytes = BENCH_SBT_STRIDE;
	dr_base.Width = w; dr_base.Height = h; dr_base.Depth = 1;

	/* Measure `runs` independent runs (each: 1 timed full build + warmup + timed frames). */
	for (UINT run = 0; run < runs; run++) {
		/* Full AS build (static BLAS + dynamic BLAS + TLAS) */
		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd_s = { 0 }, bd_d = { 0 }, bd_t = { 0 };
		bd_s.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(sblas.buf);
		bd_s.Inputs = in_s;
		bd_s.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(sblas.scratch);
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_s, 0, NULL);

		bd_d.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dblas.buf);
		bd_d.Inputs = in_d;
		bd_d.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dblas.scratch);
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_d, 0, NULL);
		rt_uav_barrier(cl, sblas.buf);
		rt_uav_barrier(cl, dblas.buf);

		bd_t.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
		bd_t.Inputs = in_t;
		bd_t.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_t, 0, NULL);
		rt_uav_barrier(cl, tlas.buf);

		ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
		ID3D12GraphicsCommandList4_ResolveQueryData(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, q_rb, 0);
		if (rt_run_list(c, cl, "bench_as_build"))
			goto out;

		UINT64 *ts = NULL;
		ID3D12Resource_Map(q_rb, 0, NULL, (void **)&ts);
		r_build[run] = (ts[1] >= ts[0]) ? (double)(ts[1] - ts[0]) * inv_freq_ms : 0.0;
		ID3D12Resource_Unmap(q_rb, 0, NULL);

		double sum_upd = 0, sum_pri = 0, sum_shd = 0, sum_bnc = 0, sum_cpu = 0, sum_wall = 0;
		for (UINT fr = 0; fr < warmup + frames; fr++) {
			float dyn_y = -0.35f + 0.18f * sinf((float)fr * 0.45f);
			/* Update dynamic sphere vertex Y on upload buffer for real refit */
			float *dv_map = NULL;
			ID3D12Resource_Map(dvb, 0, NULL, (void **)&dv_map);
			for (UINT vi = 0; vi < dmesh.vcount; vi++) {
				dv_map[vi * 3 + 0] = dmesh.verts[vi * 3 + 0];
				dv_map[vi * 3 + 1] = dmesh.verts[vi * 3 + 1] + (dyn_y + 0.35f);
				dv_map[vi * 3 + 2] = dmesh.verts[vi * 3 + 2];
			}
			ID3D12Resource_Unmap(dvb, 0, NULL);

			struct bench_cb cb;
			fill_bench_cb(&cb, w, h, fr, static_tris, dyn_y);
			void *cb_map = NULL;
			ID3D12Resource_Map(cb_buf, 0, NULL, &cb_map);
			memcpy(cb_map, &cb, sizeof(cb));
			ID3D12Resource_Unmap(cb_buf, 0, NULL);

			double t_cpu0 = rt_now_ms();
			ID3D12CommandAllocator_Reset(alloc);
			ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);

			/* Stage 0: AS update (dynamic BLAS refit + TLAS update) */
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC ud = { 0 }, ut = { 0 };
			ud.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dblas.buf);
			ud.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dblas.buf);
			ud.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dblas.scratch);
			ud.Inputs = in_d;
			ud.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
			ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ud, 0, NULL);
			rt_uav_barrier(cl, dblas.buf);

			ut.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
			ut.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
			ut.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
			ut.Inputs = in_t;
			ut.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
			ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ut, 0, NULL);
			rt_uav_barrier(cl, tlas.buf);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);

			ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
			ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
			ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
			ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(svb));
			ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(sib));
			ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(hit_pos));
			ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 4, ID3D12Resource_GetGPUVirtualAddress(hit_nm));
			ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 5, ID3D12Resource_GetGPUVirtualAddress(accum));
			ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 6, ID3D12Resource_GetGPUVirtualAddress(cb_buf));

			/* Stage 1: Primary rays */
			D3D12_DISPATCH_RAYS_DESC dr = dr_base;
			dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg0);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 2);
			ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
			rt_uav_barrier(cl, hit_pos);
			rt_uav_barrier(cl, hit_nm);
			rt_uav_barrier(cl, accum);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 3);

			/* Stage 2: Shadow rays */
			dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg1);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 4);
			ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
			rt_uav_barrier(cl, accum);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 5);

			/* Stage 3: One diffuse bounce ray */
			dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg2);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 6);
			ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
			rt_uav_barrier(cl, accum);
			ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 7);

			ID3D12GraphicsCommandList4_ResolveQueryData(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 8, q_rb, 0);
			ID3D12GraphicsCommandList4_Close(cl);
			ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };
			ID3D12CommandQueue_ExecuteCommandLists(c->queue, 1, lists);
			double cpu_ms = rt_now_ms() - t_cpu0;

			if (FAILED(ID3D12CommandQueue_Signal(c->queue, c->fence, ++c->fence_value)) ||
			    rt_wait(c, c->fence_value, "bench_frame"))
				goto out;
			double wall_ms = rt_now_ms() - t_cpu0;

			if (fr >= warmup) {
				ID3D12Resource_Map(q_rb, 0, NULL, (void **)&ts);
				sum_upd += (ts[1] >= ts[0]) ? (double)(ts[1] - ts[0]) * inv_freq_ms : 0.0;
				sum_pri += (ts[3] >= ts[2]) ? (double)(ts[3] - ts[2]) * inv_freq_ms : 0.0;
				sum_shd += (ts[5] >= ts[4]) ? (double)(ts[5] - ts[4]) * inv_freq_ms : 0.0;
				sum_bnc += (ts[7] >= ts[6]) ? (double)(ts[7] - ts[6]) * inv_freq_ms : 0.0;
				sum_cpu += cpu_ms;
				sum_wall += wall_ms;
				ID3D12Resource_Unmap(q_rb, 0, NULL);
			}
		}

		r_upd[run] = sum_upd / (double)frames;
		r_pri[run] = sum_pri / (double)frames;
		r_shd[run] = sum_shd / (double)frames;
		r_bnc[run] = sum_bnc / (double)frames;
		r_cpu[run] = sum_cpu / (double)frames;
		r_wall[run] = sum_wall / (double)frames;
		double trace_ms = r_pri[run] + r_shd[run] + r_bnc[run];
		r_mrps[run] = trace_ms > 0.0 ? ((3.0 * (double)w * (double)h) / (trace_ms * 1000.0)) : 0.0;
	}

	/* Dump last frame as tone-mapped PPM for visual verification */
	float *fb = (float *)malloc((size_t)gbuf_bytes);
	UINT *rgba = (UINT *)malloc((size_t)w * h * sizeof(UINT));
	if (fb && rgba && rt_readback(c, accum, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, gbuf_bytes, fb) == 0) {
		for (UINT i = 0; i < w * h; i++) {
			float r = fb[i * 4 + 0], g = fb[i * 4 + 1], b = fb[i * 4 + 2];
			/* Reinhard tone map + gamma 2.2 */
			r = powf(fmaxf(r / (1.0f + r), 0.0f), 1.0f / 2.2f);
			g = powf(fmaxf(g / (1.0f + g), 0.0f), 1.0f / 2.2f);
			b = powf(fmaxf(b / (1.0f + b), 0.0f), 1.0f / 2.2f);
			UINT R = (UINT)lrintf(fminf(r, 1.0f) * 255.0f);
			UINT G = (UINT)lrintf(fminf(g, 1.0f) * 255.0f);
			UINT B = (UINT)lrintf(fminf(b, 1.0f) * 255.0f);
			rgba[i] = R | (G << 8) | (B << 16) | 0xFF000000u;
		}
		char stem[64], ppm_path[MAX_PATH];
		snprintf(stem, sizeof(stem), "bench_%u_%ux%u", total_tris, w, h);
		rt_out_path(c, stem, "ppm", ppm_path, sizeof(ppm_path));
		rt_write_ppm(ppm_path, w, h, rgba);
	}
	free(rgba);
	free(fb);

	double mb, lb, hb, mu, lu, hu, mp, lp, hp, ms_, ls, hs, mbn, lbn, hbn, mc, lc, hc, mw, lw, hw, mr, lr, hr;
	median_spread(r_build, (int)runs, &mb, &lb, &hb);
	median_spread(r_upd,   (int)runs, &mu, &lu, &hu);
	median_spread(r_pri,   (int)runs, &mp, &lp, &hp);
	median_spread(r_shd,   (int)runs, &ms_, &ls, &hs);
	median_spread(r_bnc,   (int)runs, &mbn, &lbn, &hbn);
	median_spread(r_cpu,   (int)runs, &mc, &lc, &hc);
	median_spread(r_wall,  (int)runs, &mw, &lw, &hw);
	median_spread(r_mrps,  (int)runs, &mr, &lr, &hr);

	printf("  bench tris=%u res=%ux%u (runs=%u frames=%u warmup=%u):\n",
	       total_tris, w, h, runs, frames, warmup);
	printf("    AS build:  %.3f ms (spread %.3f..%.3f)\n", mb, lb, hb);
	printf("    AS update: %.3f ms (spread %.3f..%.3f)\n", mu, lu, hu);
	printf("    Primary:   %.3f ms (spread %.3f..%.3f)\n", mp, lp, hp);
	printf("    Shadow:    %.3f ms (spread %.3f..%.3f)\n", ms_, ls, hs);
	printf("    Bounce:    %.3f ms (spread %.3f..%.3f)\n", mbn, lbn, hbn);
	printf("    CPU rec:   %.3f ms (spread %.3f..%.3f)\n", mc, lc, hc);
	printf("    Wall/frm:  %.3f ms (spread %.3f..%.3f)\n", mw, lw, hw);
	printf("    Rays/sec:  %.2f Mrays/s (spread %.2f..%.2f)\n", mr, lr, hr);
	fflush(stdout);

	if (txt_f) {
		fprintf(txt_f,
			"\n[tris=%u res=%ux%u runs=%u frames=%u warmup=%u]\n"
			"as_build_ms=%.3f (%.3f..%.3f)\n"
			"as_update_ms=%.3f (%.3f..%.3f)\n"
			"primary_ms=%.3f (%.3f..%.3f)\n"
			"shadow_ms=%.3f (%.3f..%.3f)\n"
			"bounce_ms=%.3f (%.3f..%.3f)\n"
			"cpu_ms=%.3f (%.3f..%.3f)\n"
			"wall_ms=%.3f (%.3f..%.3f)\n"
			"mrays_per_sec=%.2f (%.2f..%.2f)\n",
			total_tris, w, h, runs, frames, warmup,
			mb, lb, hb, mu, lu, hu, mp, lp, hp, ms_, ls, hs, mbn, lbn, hbn,
			mc, lc, hc, mw, lw, hw, mr, lr, hr);
	}
	if (csv_f) {
		fprintf(csv_f,
			"%s,%s,%u,%u,%u,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.2f,%.2f\n",
			c->env.arch, c->env.mode, total_tris, w, h, runs,
			mb, hb - lb, mu, hu - lu, mp, hp - lp, ms_, hs - ls, mbn, hbn - lbn,
			mc, hc - lc, mw, hw - lw, mp + ms_ + mbn, (hp + hs + hbn) - (lp + ls + lbn), mr, hr - lr);
	}
	rc = 0;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg2); RT_RELEASE(rg1); RT_RELEASE(rg0);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(q_rb); RT_RELEASE(qheap);
	RT_RELEASE(cb_buf); RT_RELEASE(accum); RT_RELEASE(hit_nm); RT_RELEASE(hit_pos);
	RT_RELEASE(inst_buf); RT_RELEASE(dib); RT_RELEASE(dvb); RT_RELEASE(sib); RT_RELEASE(svb);
	rt_free_as(&tlas); rt_free_as(&dblas); rt_free_as(&sblas);
	mesh_free(&dmesh); mesh_free(&smesh);
	return rc;
}

int case_bench(struct rt_ctx *c, int argc, char **argv)
{
	UINT user_tris = 0, user_w = 0, user_h = 0;
	UINT warmup = 2, frames = 10, runs = 3;
	char txt_path[MAX_PATH], csv_path[MAX_PATH];
	FILE *txt_f = NULL, *csv_f = NULL;
	int rc = 0;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--tris") && i + 1 < argc)
			user_tris = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--res") && i + 1 < argc)
			sscanf(argv[++i], "%ux%u", &user_w, &user_h);
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
			frames = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--warmup") && i + 1 < argc)
			warmup = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--runs") && i + 1 < argc)
			runs = (UINT)strtoul(argv[++i], NULL, 10);
	}

	rt_out_path(c, "bench", "txt", txt_path, sizeof(txt_path));
	rt_out_path(c, "bench", "csv", csv_path, sizeof(csv_path));
	txt_f = fopen(txt_path, "w");
	csv_f = fopen(csv_path, "w");
	if (txt_f) rt_print_env(&c->env, txt_f);
	if (csv_f)
		fprintf(csv_f,
			"arch,mode,tris,width,height,runs,as_build_ms,as_build_spread,"
			"as_update_ms,as_update_spread,primary_ms,primary_spread,"
			"shadow_ms,shadow_spread,bounce_ms,bounce_spread,cpu_ms,cpu_spread,"
			"wall_ms,wall_spread,trace_total_ms,trace_spread,mrays_s,mrays_spread\n");

	if (user_tris || user_w) {
		UINT tr = user_tris ? user_tris : 65536;
		UINT w = user_w ? user_w : 512;
		UINT h = user_h ? user_h : 512;
		rc = run_bench_config(c, tr, w, h, warmup, frames, runs, txt_f, csv_f);
	} else {
		/* Default matrix: several triangle counts and resolutions, ~30-60s on GPU. */
		static const struct { UINT tris, w, h; } suite[] = {
			{   4096,  512, 512 },
			{  65536,  512, 512 },
			{ 262144,  512, 512 },
			{  65536, 1280, 720 },
			{ 262144, 1280, 720 },
		};
		for (size_t i = 0; i < ARRAYSIZE(suite); i++) {
			if (run_bench_config(c, suite[i].tris, suite[i].w, suite[i].h,
					     warmup, frames, runs, txt_f, csv_f) != 0) {
				rc = 1;
				break;
			}
		}
	}

	if (csv_f) fclose(csv_f);
	if (txt_f) fclose(txt_f);
	return rc;
}
