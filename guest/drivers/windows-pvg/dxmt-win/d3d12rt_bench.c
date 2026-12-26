// SPDX-License-Identifier: MIT
//
// DXR benchmark (d3d12rt bench):
//   - Closed procedural Cornell room + tessellated torus hero mesh (scalable
//     triangle counts, including 100k+ tris) + animated dynamic sphere.
//   - Fixed deterministic camera steps, warm-up excluded, 3 runs with median
//     and spread (min..max).
//   - Two independent timing methods for all five phases (AS build, AS update,
//     primary rays, shadow rays, 1 diffuse bounce):
//       1) Per-frame GPU timestamps: one phase per command list and separate
//          ExecuteCommandLists + Signal, preceded by a tiny baseline list so
//          end-of-submission GPU clocks (Kosmodrom) and hardware counter heaps
//          both yield phase deltas.
//       2) Batched CPU-fence timing: N equal dispatches recorded in one list
//          (calibrated until >= batch_ms, default 200 ms), timed on the CPU
//          clock from ExecuteCommandLists to the fence event, divided by N.
//          Gives an apples-to-apples metric across WARP, native, and vkd3d.
//   - Reports per-phase Mrays/s (primary, shadow, bounce, total), CPU record
//     time per frame, and per-frame wall time.

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

#define BENCH_SBT_STRIDE 64u
#define BENCH_MAX_RUNS 15

enum bench_phase { PHASE_AS_BUILD = 0, PHASE_AS_UPDATE, PHASE_PRIMARY, PHASE_SHADOW, PHASE_BOUNCE, PHASE_COUNT };

struct bench_cb {
	float cam_pos[4], cam_right[4], cam_up[4], cam_fwd[4];
	float light_pos[4], light_col[4], dyn_offset[4];
	UINT width, height, frame_idx, static_tri_count;
};

struct bench_mesh {
	float *verts;
	UINT *indices;
	UINT vcount, icount;
};

struct bench_state {
	struct rt_ctx *c;
	UINT target_tris, static_tris, total_tris;
	UINT w, h;
	struct bench_mesh smesh, dmesh;
	ID3D12Resource *svb, *sib, *dvb, *dib, *inst_buf;
	ID3D12Resource *hit_pos, *hit_nm, *accum, *cb_buf, *dummy_buf;
	ID3D12Resource *q_rb;
	ID3D12QueryHeap *qheap;
	struct rt_as_buf sblas, dblas, tlas;
	ID3D12RootSignature *rs;
	ID3D12StateObject *so;
	ID3D12StateObjectProperties *props;
	ID3D12Resource *rg0, *rg1, *rg2, *ms, *hg;
	D3D12_RAYTRACING_GEOMETRY_DESC g_stat, g_dyn;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_s, in_d, in_t;
	D3D12_DISPATCH_RAYS_DESC dr_base;
	ID3D12CommandAllocator *alloc[6];
	ID3D12GraphicsCommandList4 *cl[6];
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
	const float x0 = -2.0f, x1 = 2.0f, y0 = -1.5f, y1 = 1.5f, z0 = -2.5f, z1 = 2.5f;
	const float quads[6][4][3] = {
		{ {x0,y0,z0}, {x0,y1,z0}, {x0,y1,z1}, {x0,y0,z1} }, /* left */
		{ {x1,y0,z1}, {x1,y1,z1}, {x1,y1,z0}, {x1,y0,z0} }, /* right */
		{ {x0,y0,z1}, {x0,y1,z1}, {x1,y1,z1}, {x1,y0,z1} }, /* back */
		{ {x0,y0,z0}, {x0,y0,z1}, {x1,y0,z1}, {x1,y0,z0} }, /* floor */
		{ {x0,y1,z1}, {x0,y1,z0}, {x1,y1,z0}, {x1,y1,z1} }, /* ceiling */
		{ {x1,y0,z0}, {x1,y1,z0}, {x0,y1,z0}, {x0,y0,z0} }, /* front */
	};
	for (int q = 0; q < 6; q++)
		push_quad(m->verts, &m->vcount, m->indices, &m->icount,
			  quads[q][0], quads[q][1], quads[q][2], quads[q][3]);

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
	float t = (float)frame * 0.25f;
	float cam_x = 0.45f * sinf(t);
	float cam_y = 0.15f + 0.12f * cosf(t * 0.7f);
	float cam_z = -1.95f;
	float tx = 0.0f - cam_x, ty = -0.10f - cam_y, tz = 0.65f - cam_z;
	float inv = 1.0f / sqrtf(tx * tx + ty * ty + tz * tz);
	float fx = tx * inv, fy = ty * inv, fz = tz * inv;
	float rx = fz, ry = 0.0f, rz = -fx;
	float rinv = 1.0f / sqrtf(rx * rx + rz * rz);
	rx *= rinv; rz *= rinv;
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

static void bench_free_state(struct bench_state *st)
{
	for (int i = 0; i < 6; i++) {
		RT_RELEASE(st->cl[i]);
		RT_RELEASE(st->alloc[i]);
	}
	RT_RELEASE(st->hg); RT_RELEASE(st->ms);
	RT_RELEASE(st->rg2); RT_RELEASE(st->rg1); RT_RELEASE(st->rg0);
	RT_RELEASE(st->props); RT_RELEASE(st->so); RT_RELEASE(st->rs);
	RT_RELEASE(st->q_rb); RT_RELEASE(st->qheap);
	RT_RELEASE(st->dummy_buf); RT_RELEASE(st->cb_buf);
	RT_RELEASE(st->accum); RT_RELEASE(st->hit_nm); RT_RELEASE(st->hit_pos);
	RT_RELEASE(st->inst_buf); RT_RELEASE(st->dib); RT_RELEASE(st->dvb);
	RT_RELEASE(st->sib); RT_RELEASE(st->svb);
	rt_free_as(&st->tlas); rt_free_as(&st->dblas); rt_free_as(&st->sblas);
	mesh_free(&st->dmesh); mesh_free(&st->smesh);
}

static void set_tri_geom(D3D12_RAYTRACING_GEOMETRY_DESC *g, ID3D12Resource *vb, UINT vc,
			 ID3D12Resource *ib, UINT ic)
{
	g->Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g->Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g->Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	g->Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g->Triangles.IndexCount = ic;
	g->Triangles.VertexCount = vc;
	g->Triangles.IndexBuffer = ID3D12Resource_GetGPUVirtualAddress(ib);
	g->Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb);
	g->Triangles.VertexBuffer.StrideInBytes = 12;
}

static int alloc_as_for_inputs(struct rt_ctx *c,
			       const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in,
			       struct rt_as_buf *as)
{
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, in, &pi);
	UINT64 scr = pi.ScratchDataSizeInBytes > pi.UpdateScratchDataSizeInBytes
		     ? pi.ScratchDataSizeInBytes : pi.UpdateScratchDataSizeInBytes;
	as->size = RT_ALIGN(pi.ResultDataMaxSizeInBytes, 256);
	as->scratch_size = RT_ALIGN(scr, 256);
	return rt_buf(c, &rt_default_heap, as->size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &as->buf) ||
	       rt_buf(c, &rt_default_heap, as->scratch_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_COMMON, &as->scratch);
}

static int bench_init_state(struct rt_ctx *c, UINT target_tris, UINT w, UINT h, struct bench_state *st)
{
	memset(st, 0, sizeof(*st));
	st->c = c;
	st->target_tris = target_tris;
	st->w = w;
	st->h = h;

	if (build_static_scene(target_tris, &st->smesh) ||
	    build_dyn_sphere(&st->dmesh, 0.78f, -0.35f, 0.35f, 0.40f))
		return 1;
	st->static_tris = st->smesh.icount / 3;
	st->total_tris = st->static_tris + st->dmesh.icount / 3;

	if (upload_to_default(c, st->smesh.verts, (UINT64)st->smesh.vcount * 12,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &st->svb) ||
	    upload_to_default(c, st->smesh.indices, (UINT64)st->smesh.icount * 4,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &st->sib) ||
	    rt_upload(c, st->dmesh.verts, (UINT64)st->dmesh.vcount * 12, &st->dvb) ||
	    upload_to_default(c, st->dmesh.indices, (UINT64)st->dmesh.icount * 4,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &st->dib))
		return 1;

	set_tri_geom(&st->g_stat, st->svb, st->smesh.vcount, st->sib, st->smesh.icount);
	set_tri_geom(&st->g_dyn, st->dvb, st->dmesh.vcount, st->dib, st->dmesh.icount);

	st->in_s.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	st->in_s.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	st->in_s.NumDescs = 1; st->in_s.pGeometryDescs = &st->g_stat;

	st->in_d.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	st->in_d.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	st->in_d.NumDescs = 1; st->in_d.pGeometryDescs = &st->g_dyn;

	st->in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	st->in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	st->in_t.NumDescs = 2;

	if (alloc_as_for_inputs(c, &st->in_s, &st->sblas) ||
	    alloc_as_for_inputs(c, &st->in_d, &st->dblas) ||
	    alloc_as_for_inputs(c, &st->in_t, &st->tlas))
		return 1;

	D3D12_RAYTRACING_INSTANCE_DESC insts[2];
	memset(insts, 0, sizeof(insts));
	for (UINT i = 0; i < 2; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(
			i == 0 ? st->sblas.buf : st->dblas.buf);
	}
	if (rt_upload(c, insts, sizeof(insts), &st->inst_buf))
		return 1;
	st->in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(st->inst_buf);

	UINT64 gbuf_bytes = (UINT64)w * h * 16;
	if (rt_buf(c, &rt_default_heap, gbuf_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->hit_pos) ||
	    rt_buf(c, &rt_default_heap, gbuf_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->hit_nm) ||
	    rt_buf(c, &rt_default_heap, gbuf_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->accum) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &st->cb_buf) ||
	    rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &st->dummy_buf))
		return 1;

	D3D12_QUERY_HEAP_DESC qhd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 8, 0 };
	if (FAILED(ID3D12Device_CreateQueryHeap(c->dev, &qhd, &IID_ID3D12QueryHeap, (void **)&st->qheap)) ||
	    rt_buf(c, &rt_readback_heap, 8 * sizeof(UINT64), D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &st->q_rb))
		return 1;

	if (make_bench_rs(c, &st->rs))
		return 1;
	static const WCHAR *const exp_names[8] = {
		L"BenchPrimaryRG", L"BenchShadowRG", L"BenchBounceRG",
		L"BenchPrimaryMiss", L"BenchShadowMiss", L"BenchBounceMiss",
		L"BenchPrimaryCH", L"BenchBounceCH",
	};
	D3D12_EXPORT_DESC exps[8] = { { 0 } };
	for (int i = 0; i < 8; i++) exps[i].Name = exp_names[i];
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_bench, sizeof(rt_lib_bench) }, 8, exps };
	D3D12_HIT_GROUP_DESC hg0 = { L"HitBenchPrimary", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BenchPrimaryCH", NULL };
	D3D12_HIT_GROUP_DESC hg1 = { L"HitBenchBounce", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BenchBounceCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 32, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { st->rs };
	D3D12_STATE_SUBOBJECT subs[6] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg1 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 6, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&st->so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(st->so, &IID_ID3D12StateObjectProperties, (void **)&st->props))) {
		printf("  FAIL: CreateStateObject(bench) failed\n");
		return 1;
	}
	const WCHAR *hg_n[2] = { L"HitBenchPrimary", L"HitBenchBounce" };
	if (fill_bench_sbt(c, st->props, &exp_names[0], 1, &st->rg0) ||
	    fill_bench_sbt(c, st->props, &exp_names[1], 1, &st->rg1) ||
	    fill_bench_sbt(c, st->props, &exp_names[2], 1, &st->rg2) ||
	    fill_bench_sbt(c, st->props, &exp_names[3], 3, &st->ms) ||
	    fill_bench_sbt(c, st->props, hg_n, 2, &st->hg))
		return 1;

	for (int i = 0; i < 6; i++) {
		if (rt_alloc_list(c, &st->alloc[i], &st->cl[i]))
			return 1;
		ID3D12GraphicsCommandList4_Close(st->cl[i]);
	}

	st->dr_base.RayGenerationShaderRecord.SizeInBytes = BENCH_SBT_STRIDE;
	st->dr_base.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->ms);
	st->dr_base.MissShaderTable.SizeInBytes = 3 * BENCH_SBT_STRIDE;
	st->dr_base.MissShaderTable.StrideInBytes = BENCH_SBT_STRIDE;
	st->dr_base.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->hg);
	st->dr_base.HitGroupTable.SizeInBytes = 2 * BENCH_SBT_STRIDE;
	st->dr_base.HitGroupTable.StrideInBytes = BENCH_SBT_STRIDE;
	st->dr_base.Width = w;
	st->dr_base.Height = h;
	st->dr_base.Depth = 1;
	return 0;
}

static void update_frame_inputs(struct bench_state *st, UINT fr)
{
	float dyn_y = -0.35f + 0.18f * sinf((float)fr * 0.45f);
	float *dv_map = NULL;
	ID3D12Resource_Map(st->dvb, 0, NULL, (void **)&dv_map);
	for (UINT vi = 0; vi < st->dmesh.vcount; vi++) {
		dv_map[vi * 3 + 0] = st->dmesh.verts[vi * 3 + 0];
		dv_map[vi * 3 + 1] = st->dmesh.verts[vi * 3 + 1] + (dyn_y + 0.35f);
		dv_map[vi * 3 + 2] = st->dmesh.verts[vi * 3 + 2];
	}
	ID3D12Resource_Unmap(st->dvb, 0, NULL);

	struct bench_cb cb;
	fill_bench_cb(&cb, st->w, st->h, fr, st->static_tris, dyn_y);
	void *cb_map = NULL;
	ID3D12Resource_Map(st->cb_buf, 0, NULL, &cb_map);
	memcpy(cb_map, &cb, sizeof(cb));
	ID3D12Resource_Unmap(st->cb_buf, 0, NULL);
}

static void rec_as_build(struct bench_state *st, ID3D12GraphicsCommandList4 *cl)
{
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd_s = { 0 }, bd_d = { 0 }, bd_t = { 0 };
	bd_s.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->sblas.buf);
	bd_s.Inputs = st->in_s;
	bd_s.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->sblas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_s, 0, NULL);

	bd_d.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.buf);
	bd_d.Inputs = st->in_d;
	bd_d.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_d, 0, NULL);
	rt_uav_barrier(cl, st->sblas.buf);
	rt_uav_barrier(cl, st->dblas.buf);

	bd_t.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	bd_t.Inputs = st->in_t;
	bd_t.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_t, 0, NULL);
	rt_uav_barrier(cl, st->tlas.buf);
}

static void rec_as_update(struct bench_state *st, ID3D12GraphicsCommandList4 *cl)
{
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC ud = { 0 }, ut = { 0 };
	ud.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.buf);
	ud.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.buf);
	ud.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.scratch);
	ud.Inputs = st->in_d;
	ud.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ud, 0, NULL);
	rt_uav_barrier(cl, st->dblas.buf);

	ut.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	ut.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	ut.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.scratch);
	ut.Inputs = st->in_t;
	ut.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ut, 0, NULL);
	rt_uav_barrier(cl, st->tlas.buf);
}

static void rec_bind_rt(struct bench_state *st, ID3D12GraphicsCommandList4 *cl)
{
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, st->so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, st->rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(st->svb));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(st->sib));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(st->hit_pos));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 4, ID3D12Resource_GetGPUVirtualAddress(st->hit_nm));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 5, ID3D12Resource_GetGPUVirtualAddress(st->accum));
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 6, ID3D12Resource_GetGPUVirtualAddress(st->cb_buf));
}

static void rec_ray_pass(struct bench_state *st, ID3D12GraphicsCommandList4 *cl, enum bench_phase ph)
{
	D3D12_DISPATCH_RAYS_DESC dr = st->dr_base;
	if (ph == PHASE_PRIMARY)
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg0);
	else if (ph == PHASE_SHADOW)
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg1);
	else
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg2);
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	if (ph == PHASE_PRIMARY) {
		rt_uav_barrier(cl, st->hit_pos);
		rt_uav_barrier(cl, st->hit_nm);
	}
	rt_uav_barrier(cl, st->accum);
}

static int reset_cl(struct bench_state *st, int idx)
{
	RT_CHECK("Reset(alloc)", ID3D12CommandAllocator_Reset(st->alloc[idx]));
	RT_CHECK("Reset(cl)", ID3D12GraphicsCommandList4_Reset(st->cl[idx], st->alloc[idx], NULL));
	return 0;
}

static int submit_cl_nosync(struct bench_state *st, int idx)
{
	ID3D12CommandList *lists[1] = { (ID3D12CommandList *)st->cl[idx] };
	RT_CHECK("Close", ID3D12GraphicsCommandList4_Close(st->cl[idx]));
	ID3D12CommandQueue_ExecuteCommandLists(st->c->queue, 1, lists);
	/* Signal after each ExecuteCommandLists forces a distinct submission /
	 * commit boundary for end-of-commit GPU clocks without stalling the CPU. */
	RT_CHECK("Signal", ID3D12CommandQueue_Signal(st->c->queue, st->c->fence, ++st->c->fence_value));
	return 0;
}

static int resolve_timestamps(struct bench_state *st, UINT count, UINT64 *out_ts)
{
	UINT64 *ts = NULL;
	if (reset_cl(st, 5))
		return 1;
	ID3D12GraphicsCommandList4_ResolveQueryData(st->cl[5], st->qheap, D3D12_QUERY_TYPE_TIMESTAMP,
						    0, count, st->q_rb, 0);
	if (submit_cl_nosync(st, 5) || rt_wait(st->c, st->c->fence_value, "bench_resolve_ts"))
		return 1;
	RT_CHECK("Map(q_rb)", ID3D12Resource_Map(st->q_rb, 0, NULL, (void **)&ts));
	memcpy(out_ts, ts, (size_t)count * sizeof(UINT64));
	ID3D12Resource_Unmap(st->q_rb, 0, NULL);
	return 0;
}

static int run_batch_once(struct bench_state *st, enum bench_phase ph, UINT count, double *elapsed_ms)
{
	ID3D12CommandList *lists[1] = { (ID3D12CommandList *)st->cl[0] };
	static const char *const labels[PHASE_COUNT] = {
		"batch_as_build", "batch_as_update", "batch_primary", "batch_shadow", "batch_bounce"
	};

	if (reset_cl(st, 0))
		return 1;
	if (ph >= PHASE_PRIMARY)
		rec_bind_rt(st, st->cl[0]);
	for (UINT i = 0; i < count; i++) {
		if (ph == PHASE_AS_BUILD)
			rec_as_build(st, st->cl[0]);
		else if (ph == PHASE_AS_UPDATE)
			rec_as_update(st, st->cl[0]);
		else
			rec_ray_pass(st, st->cl[0], ph);
	}
	RT_CHECK("Close(batch)", ID3D12GraphicsCommandList4_Close(st->cl[0]));

	double t0 = rt_now_ms();
	ID3D12CommandQueue_ExecuteCommandLists(st->c->queue, 1, lists);
	RT_CHECK("Signal(batch)", ID3D12CommandQueue_Signal(st->c->queue, st->c->fence, ++st->c->fence_value));
	if (rt_wait(st->c, st->c->fence_value, labels[ph]))
		return 1;
	*elapsed_ms = rt_now_ms() - t0;
	return 0;
}

static int measure_phase_batched(struct bench_state *st, enum bench_phase ph,
				 UINT batch_target_ms, UINT runs,
				 UINT *out_n, double *out_ms)
{
	UINT max_batch = (ph == PHASE_AS_BUILD) ? 64u : (ph == PHASE_AS_UPDATE ? 256u : 512u);
	UINT n = 1;
	double probe = 0.0;

	/* Warm-up + calibration probe starting at N = 1 */
	if (run_batch_once(st, ph, 1, &probe))
		return 1;
	if (batch_target_ms > 0) {
		while (probe < (double)batch_target_ms * 0.65 && n < max_batch) {
			double scale = (double)batch_target_ms / (probe > 0.05 ? probe : 0.05);
			UINT next_n = (UINT)ceil((double)n * scale);
			UINT min_step = (probe < (double)batch_target_ms * 0.25) ? (n * 2u) : (n + 1u);
			UINT max_step = n * 8u;
			if (next_n < min_step) next_n = min_step;
			if (next_n > max_step) next_n = max_step;
			if (next_n > max_batch) next_n = max_batch;
			if (next_n <= n)
				break;
			n = next_n;
			if (run_batch_once(st, ph, n, &probe))
				return 1;
			if (probe >= (double)batch_target_ms * 1.5)
				break;
		}
	}
	*out_n = n;
	for (UINT r = 0; r < runs; r++) {
		double el = 0.0;
		if (run_batch_once(st, ph, n, &el))
			return 1;
		out_ms[r] = el / (double)n;
	}
	return 0;
}

static double calc_mrps(double rays, double ms)
{
	return ms > 0.0 ? (rays / (ms * 1000.0)) : 0.0;
}

static void dump_bench_ppm(struct bench_state *st)
{
	UINT64 gbuf_bytes = (UINT64)st->w * st->h * 16;
	float *fb = (float *)malloc((size_t)gbuf_bytes);
	UINT *rgba = (UINT *)malloc((size_t)st->w * st->h * sizeof(UINT));
	if (fb && rgba &&
	    rt_readback(st->c, st->accum, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, gbuf_bytes, fb) == 0) {
		for (UINT i = 0; i < st->w * st->h; i++) {
			float r = fb[i * 4 + 0], g = fb[i * 4 + 1], b = fb[i * 4 + 2];
			r = powf(fmaxf(r / (1.0f + r), 0.0f), 1.0f / 2.2f);
			g = powf(fmaxf(g / (1.0f + g), 0.0f), 1.0f / 2.2f);
			b = powf(fmaxf(b / (1.0f + b), 0.0f), 1.0f / 2.2f);
			UINT R = (UINT)lrintf(fminf(r, 1.0f) * 255.0f);
			UINT G = (UINT)lrintf(fminf(g, 1.0f) * 255.0f);
			UINT B = (UINT)lrintf(fminf(b, 1.0f) * 255.0f);
			rgba[i] = R | (G << 8) | (B << 16) | 0xFF000000u;
		}
		char stem[64], ppm_path[MAX_PATH];
		snprintf(stem, sizeof(stem), "bench_%u_%ux%u", st->total_tris, st->w, st->h);
		rt_out_path(st->c, stem, "ppm", ppm_path, sizeof(ppm_path));
		rt_write_ppm(ppm_path, st->w, st->h, rgba);
	}
	free(rgba);
	free(fb);
}

static int run_bench_config(struct rt_ctx *c, UINT target_tris, UINT w, UINT h,
			    UINT warmup, UINT frames, UINT runs, UINT batch_ms,
			    FILE *txt_f, FILE *csv_f)
{
	struct bench_state st;
	double gpu_ms[PHASE_COUNT][BENCH_MAX_RUNS];
	double bat_ms[PHASE_COUNT][BENCH_MAX_RUNS];
	double r_cpu[BENCH_MAX_RUNS], r_wall[BENCH_MAX_RUNS];
	double bat_mrps[4][BENCH_MAX_RUNS], gpu_mrps[4][BENCH_MAX_RUNS];
	UINT bat_n[PHASE_COUNT] = { 0 };
	double inv_freq_ms = c->env.ts_freq ? (1000.0 / (double)c->env.ts_freq) : 0.0;
	double px_count = (double)w * (double)h;
	int rc = 1;

	if (runs > BENCH_MAX_RUNS) runs = BENCH_MAX_RUNS;
	if (bench_init_state(c, target_tris, w, h, &st))
		goto out;

	/* Part 1: Per-frame GPU timestamps (one phase per ExecuteCommandLists) */
	for (UINT run = 0; run < runs; run++) {
		UINT64 ts[8] = { 0 };
		update_frame_inputs(&st, 0);

		/* Full AS build with tiny baseline list first */
		if (reset_cl(&st, 0) || reset_cl(&st, 1))
			goto out;
		ID3D12GraphicsCommandList4_CopyBufferRegion(st.cl[0], st.dummy_buf, 0, st.cb_buf, 0, 16);
		ID3D12GraphicsCommandList4_EndQuery(st.cl[0], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
		rec_as_build(&st, st.cl[1]);
		ID3D12GraphicsCommandList4_EndQuery(st.cl[1], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
		if (submit_cl_nosync(&st, 0) || submit_cl_nosync(&st, 1) ||
		    rt_wait(c, c->fence_value, "bench_as_build_ts") ||
		    resolve_timestamps(&st, 2, ts))
			goto out;
		gpu_ms[PHASE_AS_BUILD][run] = (ts[1] >= ts[0]) ? (double)(ts[1] - ts[0]) * inv_freq_ms : 0.0;

		double sum_gpu[PHASE_COUNT] = { 0 }, sum_cpu = 0.0, sum_wall = 0.0;
		for (UINT fr = 0; fr < warmup + frames; fr++) {
			update_frame_inputs(&st, fr);

			double t_cpu0 = rt_now_ms();
			for (int i = 0; i < 5; i++) {
				if (reset_cl(&st, i))
					goto out;
			}
			/* CL 0: tiny baseline submit for start-of-frame GPU clock */
			ID3D12GraphicsCommandList4_CopyBufferRegion(st.cl[0], st.dummy_buf, 0, st.cb_buf, 0, 16);
			ID3D12GraphicsCommandList4_EndQuery(st.cl[0], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
			/* CL 1: AS update */
			rec_as_update(&st, st.cl[1]);
			ID3D12GraphicsCommandList4_EndQuery(st.cl[1], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
			/* CL 2: Primary rays */
			rec_bind_rt(&st, st.cl[2]);
			rec_ray_pass(&st, st.cl[2], PHASE_PRIMARY);
			ID3D12GraphicsCommandList4_EndQuery(st.cl[2], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 2);
			/* CL 3: Shadow rays */
			rec_bind_rt(&st, st.cl[3]);
			rec_ray_pass(&st, st.cl[3], PHASE_SHADOW);
			ID3D12GraphicsCommandList4_EndQuery(st.cl[3], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 3);
			/* CL 4: One diffuse bounce ray */
			rec_bind_rt(&st, st.cl[4]);
			rec_ray_pass(&st, st.cl[4], PHASE_BOUNCE);
			ID3D12GraphicsCommandList4_EndQuery(st.cl[4], st.qheap, D3D12_QUERY_TYPE_TIMESTAMP, 4);

			for (int i = 0; i < 5; i++) {
				if (submit_cl_nosync(&st, i))
					goto out;
			}
			double cpu_ms = rt_now_ms() - t_cpu0;

			if (rt_wait(c, c->fence_value, "bench_frame_ts"))
				goto out;
			double wall_ms = rt_now_ms() - t_cpu0;

			if (resolve_timestamps(&st, 5, ts))
				goto out;

			if (fr >= warmup) {
				for (int p = PHASE_AS_UPDATE; p < PHASE_COUNT; p++) {
					UINT64 t_a = ts[p - 1], t_b = ts[p];
					sum_gpu[p] += (t_b >= t_a) ? (double)(t_b - t_a) * inv_freq_ms : 0.0;
				}
				sum_cpu += cpu_ms;
				sum_wall += wall_ms;
			}
		}

		for (int p = PHASE_AS_UPDATE; p < PHASE_COUNT; p++)
			gpu_ms[p][run] = sum_gpu[p] / (double)frames;
		r_cpu[run] = sum_cpu / (double)frames;
		r_wall[run] = sum_wall / (double)frames;
		gpu_mrps[0][run] = calc_mrps(px_count, gpu_ms[PHASE_PRIMARY][run]);
		gpu_mrps[1][run] = calc_mrps(px_count, gpu_ms[PHASE_SHADOW][run]);
		gpu_mrps[2][run] = calc_mrps(px_count, gpu_ms[PHASE_BOUNCE][run]);
		gpu_mrps[3][run] = calc_mrps(3.0 * px_count,
					     gpu_ms[PHASE_PRIMARY][run] + gpu_ms[PHASE_SHADOW][run] + gpu_ms[PHASE_BOUNCE][run]);
	}

	/* Dump clean last frame before batched shadow/bounce accumulation */
	dump_bench_ppm(&st);

	/* Part 2: Batched CPU-fence timing (ExecuteCommandLists -> Fence, N in a row) */
	update_frame_inputs(&st, 0);
	for (int p = 0; p < PHASE_COUNT; p++) {
		if (measure_phase_batched(&st, (enum bench_phase)p, batch_ms, runs,
					  &bat_n[p], bat_ms[p]))
			goto out;
	}
	for (UINT run = 0; run < runs; run++) {
		bat_mrps[0][run] = calc_mrps(px_count, bat_ms[PHASE_PRIMARY][run]);
		bat_mrps[1][run] = calc_mrps(px_count, bat_ms[PHASE_SHADOW][run]);
		bat_mrps[2][run] = calc_mrps(px_count, bat_ms[PHASE_BOUNCE][run]);
		bat_mrps[3][run] = calc_mrps(3.0 * px_count,
					     bat_ms[PHASE_PRIMARY][run] + bat_ms[PHASE_SHADOW][run] + bat_ms[PHASE_BOUNCE][run]);
	}

	double bm[PHASE_COUNT], bl[PHASE_COUNT], bh[PHASE_COUNT];
	double gm[PHASE_COUNT], gl[PHASE_COUNT], gh[PHASE_COUNT];
	double brm[4], brl[4], brh[4], grm[4], grl[4], grh[4];
	double mc, lc, hc, mw, lw, hw;
	for (int p = 0; p < PHASE_COUNT; p++) {
		median_spread(bat_ms[p], (int)runs, &bm[p], &bl[p], &bh[p]);
		median_spread(gpu_ms[p], (int)runs, &gm[p], &gl[p], &gh[p]);
	}
	for (int k = 0; k < 4; k++) {
		median_spread(bat_mrps[k], (int)runs, &brm[k], &brl[k], &brh[k]);
		median_spread(gpu_mrps[k], (int)runs, &grm[k], &grl[k], &grh[k]);
	}
	median_spread(r_cpu, (int)runs, &mc, &lc, &hc);
	median_spread(r_wall, (int)runs, &mw, &lw, &hw);

	double bat_trace = bm[PHASE_PRIMARY] + bm[PHASE_SHADOW] + bm[PHASE_BOUNCE];
	double gpu_trace = gm[PHASE_PRIMARY] + gm[PHASE_SHADOW] + gm[PHASE_BOUNCE];

	static const char *const ray_lbl[3] = { "Primary", "Shadow", "Bounce" };
	printf("  bench tris=%u res=%ux%u (runs=%u frames=%u warmup=%u batch_ms=%u):\n",
	       st.total_tris, w, h, runs, frames, warmup, batch_ms);
	printf("    [batched CPU-fence: ExecuteCommandLists -> Fence, N/submit]\n");
	printf("    AS build  (N=%3u): %7.3f ms (%.3f..%.3f)\n", bat_n[0], bm[0], bl[0], bh[0]);
	printf("    AS update (N=%3u): %7.3f ms (%.3f..%.3f)\n", bat_n[1], bm[1], bl[1], bh[1]);
	for (int k = 0; k < 3; k++)
		printf("    %-9s (N=%3u): %7.3f ms (%.3f..%.3f) | %7.2f Mrays/s (%.2f..%.2f)\n",
		       ray_lbl[k], bat_n[k + 2], bm[k + 2], bl[k + 2], bh[k + 2], brm[k], brl[k], brh[k]);
	printf("    Total rays:        %7.3f ms               | %7.2f Mrays/s (%.2f..%.2f)\n",
	       bat_trace, brm[3], brl[3], brh[3]);
	printf("    [per-frame GPU timestamps: 1 phase/submit]\n");
	printf("    GPU build:         %7.3f ms (%.3f..%.3f)\n", gm[0], gl[0], gh[0]);
	printf("    GPU update:        %7.3f ms (%.3f..%.3f)\n", gm[1], gl[1], gh[1]);
	for (int k = 0; k < 3; k++)
		printf("    GPU %-13s: %7.3f ms (%.3f..%.3f) | %7.2f Mrays/s (%.2f..%.2f)\n",
		       ray_lbl[k], gm[k + 2], gl[k + 2], gh[k + 2], grm[k], grl[k], grh[k]);
	printf("    GPU total:         %7.3f ms               | %7.2f Mrays/s (%.2f..%.2f)\n",
	       gpu_trace, grm[3], grl[3], grh[3]);
	printf("    CPU rec:           %7.3f ms (%.3f..%.3f)\n"
	       "    Wall/frm:          %7.3f ms (%.3f..%.3f)\n",
	       mc, lc, hc, mw, lw, hw);
	fflush(stdout);

	if (txt_f) {
		static const char *const pnames[PHASE_COUNT] = {
			"as_build", "as_update", "primary", "shadow", "bounce"
		};
		static const char *const rnames[4] = { "primary", "shadow", "bounce", "total" };
		fprintf(txt_f, "\n[tris=%u res=%ux%u runs=%u frames=%u warmup=%u batch_ms=%u]\n",
			st.total_tris, w, h, runs, frames, warmup, batch_ms);
		fprintf(txt_f, "batch_n=%u,%u,%u,%u,%u\n",
			bat_n[0], bat_n[1], bat_n[2], bat_n[3], bat_n[4]);
		for (int p = 0; p < PHASE_COUNT; p++)
			fprintf(txt_f, "fence_%s_ms=%.3f (%.3f..%.3f)\n", pnames[p], bm[p], bl[p], bh[p]);
		for (int k = 0; k < 4; k++)
			fprintf(txt_f, "fence_%s_mrays_s=%.2f (%.2f..%.2f)\n", rnames[k], brm[k], brl[k], brh[k]);
		for (int p = 0; p < PHASE_COUNT; p++)
			fprintf(txt_f, "gpu_%s_ms=%.3f (%.3f..%.3f)\n", pnames[p], gm[p], gl[p], gh[p]);
		for (int k = 0; k < 4; k++)
			fprintf(txt_f, "gpu_%s_mrays_s=%.2f (%.2f..%.2f)\n", rnames[k], grm[k], grl[k], grh[k]);
		fprintf(txt_f, "cpu_ms=%.3f (%.3f..%.3f)\nwall_ms=%.3f (%.3f..%.3f)\n",
			mc, lc, hc, mw, lw, hw);
	}
	if (csv_f) {
		fprintf(csv_f,
			"%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,"
			"%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
			"%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
			"%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,"
			"%.2f,%.2f,%.2f,%.2f,%.3f,%.3f,%.3f,%.3f\n",
			c->env.arch, c->env.mode, st.total_tris, w, h, runs,
			bat_n[0], bat_n[1], bat_n[2], bat_n[3], bat_n[4],
			bm[0], bh[0] - bl[0], bm[1], bh[1] - bl[1], bm[2], bh[2] - bl[2],
			bm[3], bh[3] - bl[3], bm[4], bh[4] - bl[4],
			brm[0], brh[0] - brl[0], brm[1], brh[1] - brl[1],
			brm[2], brh[2] - brl[2], brm[3], brh[3] - brl[3],
			gm[0], gh[0] - gl[0], gm[1], gh[1] - gl[1], gm[2], gh[2] - gl[2],
			gm[3], gh[3] - gl[3], gm[4], gh[4] - gl[4],
			grm[0], grm[1], grm[2], grm[3],
			mc, hc - lc, mw, hw - lw);
	}
	rc = 0;
out:
	bench_free_state(&st);
	return rc;
}

int case_bench(struct rt_ctx *c, int argc, char **argv)
{
	UINT user_tris = 0, user_w = 0, user_h = 0;
	UINT warmup = 2, frames = 6, runs = 3, batch_ms = 200;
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
		else if (!strcmp(argv[i], "--batch-ms") && i + 1 < argc)
			batch_ms = (UINT)strtoul(argv[++i], NULL, 10);
	}

	if (frames < 1) frames = 1;
	if (runs < 1) runs = 1;

	rt_out_path(c, "bench", "txt", txt_path, sizeof(txt_path));
	rt_out_path(c, "bench", "csv", csv_path, sizeof(csv_path));
	txt_f = fopen(txt_path, "w");
	csv_f = fopen(csv_path, "w");
	if (txt_f) rt_print_env(&c->env, txt_f);
	if (csv_f)
		fprintf(csv_f,
			"arch,mode,tris,width,height,runs,n_build,n_update,n_primary,n_shadow,n_bounce,"
			"fence_build_ms,fence_build_spread,fence_update_ms,fence_update_spread,"
			"fence_primary_ms,fence_primary_spread,fence_shadow_ms,fence_shadow_spread,"
			"fence_bounce_ms,fence_bounce_spread,"
			"fence_primary_mrays_s,fence_primary_mrays_spread,"
			"fence_shadow_mrays_s,fence_shadow_mrays_spread,"
			"fence_bounce_mrays_s,fence_bounce_mrays_spread,"
			"fence_total_mrays_s,fence_total_mrays_spread,"
			"gpu_build_ms,gpu_build_spread,gpu_update_ms,gpu_update_spread,"
			"gpu_primary_ms,gpu_primary_spread,gpu_shadow_ms,gpu_shadow_spread,"
			"gpu_bounce_ms,gpu_bounce_spread,"
			"gpu_primary_mrays_s,gpu_shadow_mrays_s,gpu_bounce_mrays_s,gpu_total_mrays_s,"
			"cpu_ms,cpu_spread,wall_ms,wall_spread\n");

	if (user_tris || user_w) {
		UINT tr = user_tris ? user_tris : 131072;
		UINT w = user_w ? user_w : 1920;
		UINT h = user_h ? user_h : 1080;
		rc = run_bench_config(c, tr, w, h, warmup, frames, runs, batch_ms, txt_f, csv_f);
	} else {
		/* Default matrix: several triangle counts (5k..263k) and resolutions
		 * including 1920x1080 at 100k+ triangles, fitting in ~45-60s on GPU. */
		static const struct { UINT tris, w, h; } suite[] = {
			{   4096,  512,  512 },
			{  65536,  512,  512 },
			{ 131072, 1280,  720 },
			{ 131072, 1920, 1080 },
			{ 262144, 1920, 1080 },
		};
		for (size_t i = 0; i < ARRAYSIZE(suite); i++) {
			if (run_bench_config(c, suite[i].tris, suite[i].w, suite[i].h,
					     warmup, frames, runs, batch_ms, txt_f, csv_f) != 0) {
				rc = 1;
				break;
			}
		}
	}

	if (csv_f) fclose(csv_f);
	if (txt_f) fclose(txt_f);
	return rc;
}
