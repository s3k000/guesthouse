// SPDX-License-Identifier: MIT
//
// Deferred hybrid DXR pipeline case (rt_hybrid_frame) and shared hybrid helpers:
//   - Pass 1: Raster G-buffer (MRT: Pos+Rough, Norm+Metal, Albedo+inline PS RayQuery)
//             + D32_FLOAT depth buffer
//   - Pass 2: RT soft shadows (DispatchRays -> R16_FLOAT)
//   - Pass 3: RT reflections (DispatchRays -> R16G16B16A16_FLOAT)
//   - Pass 4: RT ambient occlusion (DispatchRays -> R16_FLOAT)
//   - Pass 5: Spatial bilateral denoiser + composite compute pass (groupshared 12x12)

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

struct h_vert {
	float px, py, pz;
	float nx, ny, nz;
	float r, g, b, rough;
};

struct h_mesh {
	struct h_vert *v;
	UINT count, cap;
};

static void hm_push_tri(struct h_mesh *m,
			const float p0[3], const float p1[3], const float p2[3],
			const float n[3], const float cr[4])
{
	if (m->count + 3 > m->cap) {
		UINT nc = m->cap ? m->cap * 2 : 256;
		m->v = (struct h_vert *)realloc(m->v, (size_t)nc * sizeof(struct h_vert));
		m->cap = nc;
	}
	const float *pts[3] = { p0, p1, p2 };
	for (int k = 0; k < 3; k++) {
		struct h_vert *o = &m->v[m->count++];
		o->px = pts[k][0]; o->py = pts[k][1]; o->pz = pts[k][2];
		o->nx = n[0]; o->ny = n[1]; o->nz = n[2];
		o->r = cr[0]; o->g = cr[1]; o->b = cr[2]; o->rough = cr[3];
	}
}

static void hm_push_quad(struct h_mesh *m,
			 const float p0[3], const float p1[3], const float p2[3], const float p3[3],
			 const float n[3], const float cr[4])
{
	hm_push_tri(m, p0, p1, p2, n, cr);
	hm_push_tri(m, p0, p2, p3, n, cr);
}

static void hm_push_box(struct h_mesh *m, float cx, float cy, float cz,
			float hx, float hy, float hz, const float cr[4])
{
	float x0 = cx - hx, x1 = cx + hx, y0 = cy - hy, y1 = cy + hy, z0 = cz - hz, z1 = cz + hz;
	const float f[6][4][3] = {
		{ {x0,y0,z0}, {x0,y1,z0}, {x1,y1,z0}, {x1,y0,z0} },
		{ {x1,y0,z1}, {x1,y1,z1}, {x0,y1,z1}, {x0,y0,z1} },
		{ {x0,y0,z1}, {x0,y1,z1}, {x0,y1,z0}, {x0,y0,z0} },
		{ {x1,y0,z0}, {x1,y1,z0}, {x1,y1,z1}, {x1,y0,z1} },
		{ {x0,y1,z0}, {x0,y1,z1}, {x1,y1,z1}, {x1,y1,z0} },
		{ {x0,y0,z1}, {x0,y0,z0}, {x1,y0,z0}, {x1,y0,z1} },
	};
	const float ns[6][3] = {
		{0,0,-1}, {0,0,1}, {-1,0,0}, {1,0,0}, {0,1,0}, {0,-1,0}
	};
	for (int i = 0; i < 6; i++)
		hm_push_quad(m, f[i][0], f[i][1], f[i][2], f[i][3], ns[i], cr);
}

static void hm_push_octa(struct h_mesh *m, float cx, float cy, float cz, float rad, const float cr[4])
{
	const float v[6][3] = {
		{ cx, cy + rad, cz }, { cx, cy - rad, cz },
		{ cx + rad, cy, cz }, { cx - rad, cy, cz },
		{ cx, cy, cz + rad }, { cx, cy, cz - rad },
	};
	static const int idx[8][3] = {
		{0,2,5}, {0,5,3}, {0,3,4}, {0,4,2},
		{1,5,2}, {1,3,5}, {1,4,3}, {1,2,4},
	};
	for (int i = 0; i < 8; i++) {
		const float *a = v[idx[i][0]], *b = v[idx[i][1]], *c = v[idx[i][2]];
		float ux = b[0]-a[0], uy = b[1]-a[1], uz = b[2]-a[2];
		float vx = c[0]-a[0], vy = c[1]-a[1], vz = c[2]-a[2];
		float nx = uy*vz - uz*vy, ny = uz*vx - ux*vz, nz = ux*vy - uy*vx;
		float il = 1.0f / sqrtf(nx*nx + ny*ny + nz*nz + 1e-8f);
		float n[3] = { nx*il, ny*il, nz*il };
		float mx = (a[0]+b[0]+c[0])/3.0f - cx, my = (a[1]+b[1]+c[1])/3.0f - cy, mz = (a[2]+b[2]+c[2])/3.0f - cz;
		if (n[0]*mx + n[1]*my + n[2]*mz < 0.0f) { n[0]=-n[0]; n[1]=-n[1]; n[2]=-n[2]; }
		hm_push_tri(m, a, b, c, n, cr);
	}
}

static void build_view_proj(const float eye[3], const float at[3], float aspect, float out[16])
{
	float zx = at[0]-eye[0], zy = at[1]-eye[1], zz = at[2]-eye[2];
	float zl = 1.0f / sqrtf(zx*zx + zy*zy + zz*zz);
	zx *= zl; zy *= zl; zz *= zl;
	float xx = zz, xy = 0.0f, xz = -zx;
	float xl = 1.0f / sqrtf(xx*xx + xz*xz);
	xx *= xl; xz *= xl;
	float yx = zy*xz - zz*xy, yy = zz*xx - zx*xz, yz = zx*xy - zy*xx;

	float fy = 1.0f / tanf(50.0f * 0.5f * 3.14159265f / 180.0f);
	float fx = fy / aspect;
	float zn = 0.1f, zf = 25.0f;
	float a = zf / (zf - zn), b = -zn * a;

	float V[4][4] = {
		{ xx, xy, xz, -(xx*eye[0] + xy*eye[1] + xz*eye[2]) },
		{ yx, yy, yz, -(yx*eye[0] + yy*eye[1] + yz*eye[2]) },
		{ zx, zy, zz, -(zx*eye[0] + zy*eye[1] + zz*eye[2]) },
		{  0,  0,  0, 1.0f },
	};
	float P[4][4] = {
		{ fx,  0, 0, 0 },
		{  0, fy, 0, 0 },
		{  0,  0, a, b },
		{  0,  0, 1, 0 },
	};
	for (int r = 0; r < 4; r++) {
		for (int c = 0; c < 4; c++) {
			float s = 0.0f;
			for (int k = 0; k < 4; k++) s += P[r][k] * V[k][c];
			out[c * 4 + r] = s;
		}
	}
}

struct gbuf_cb_data {
	float view_proj[16];
	float light_pos[4];
	float params[4];
};

struct hybrid_cb_data {
	float cam_pos[4];
	float light_pos[4];
	UINT dims[4];
};

struct denoise_cb_data {
	float light_pos[4];
	UINT dims[4];
};

void rt_hybrid_free(struct rt_hybrid_state *st)
{
	RT_RELEASE(st->cl); RT_RELEASE(st->alloc);
	RT_RELEASE(st->hg_sbt); RT_RELEASE(st->ms_sbt);
	RT_RELEASE(st->rg_ao); RT_RELEASE(st->rg_rf); RT_RELEASE(st->rg_sh);
	RT_RELEASE(st->rt_props); RT_RELEASE(st->rt_so);
	RT_RELEASE(st->den_pso); RT_RELEASE(st->gbuf_pso);
	RT_RELEASE(st->den_rs); RT_RELEASE(st->rt_rs); RT_RELEASE(st->gbuf_rs);
	RT_RELEASE(st->srv_heap); RT_RELEASE(st->dsv_heap); RT_RELEASE(st->rtv_heap);
	RT_RELEASE(st->den_cb); RT_RELEASE(st->hyb_cb); RT_RELEASE(st->gbuf_cb);
	RT_RELEASE(st->out_buf); RT_RELEASE(st->rt_ao); RT_RELEASE(st->rt_refl); RT_RELEASE(st->rt_sh);
	RT_RELEASE(st->depth_buf); RT_RELEASE(st->g_alb); RT_RELEASE(st->g_norm); RT_RELEASE(st->g_pos);
	RT_RELEASE(st->inst_buf);
	rt_free_as(&st->tlas);
	for (int i = 0; i < 5; i++) {
		rt_free_as(&st->blas[i]);
		RT_RELEASE(st->vbs[i]);
	}
}

static int make_tex2d(struct rt_ctx *c, UINT w, UINT h, DXGI_FORMAT fmt,
		      D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES st,
		      const D3D12_CLEAR_VALUE *cv, ID3D12Resource **out)
{
	D3D12_RESOURCE_DESC d;
	memset(&d, 0, sizeof(d));
	d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
	d.Format = fmt; d.SampleDesc.Count = 1; d.Flags = flags;
	RT_CHECK("CreateCommittedResource(tex2d)",
		 ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE,
						      &d, st, cv, &IID_ID3D12Resource, (void **)out));
	return 0;
}

int rt_hybrid_init(struct rt_ctx *c, UINT w, UINT h, UINT mode, UINT heap_entries,
		   struct rt_hybrid_state *st)
{
	struct h_mesh parts[5];
	memset(st, 0, sizeof(*st));
	memset(parts, 0, sizeof(parts));
	st->c = c;
	st->w = w; st->h = h;
	st->mode = mode;
	st->out_w = (mode == 0) ? (w * 2u) : w;
	st->out_h = (mode == 0) ? (h * 2u) : h;
	st->heap_entries = heap_entries < 64u ? 64u : heap_entries;

	/* Part 0: glossy floor + matte back wall (overlap corners slightly so corner rays stay watertight) */
	const float fl0[3]={-2.06f,-1,-3.2f}, fl1[3]={-2.06f,-1,2.06f}, fl2[3]={2.06f,-1,2.06f}, fl3[3]={2.06f,-1,-3.2f}, n_up[3]={0,1,0};
	const float bw0[3]={-2.06f,-1.06f,2}, bw1[3]={-2.06f,2.25f,2}, bw2[3]={2.06f,2.25f,2}, bw3[3]={2.06f,-1.06f,2}, n_bk[3]={0,0,-1};
	const float c_fl[4]={0.76f,0.75f,0.72f,0.18f}, c_bw[4]={0.78f,0.77f,0.74f,0.70f};
	hm_push_quad(&parts[0], fl0, fl1, fl2, fl3, n_up, c_fl);
	hm_push_quad(&parts[0], bw0, bw1, bw2, bw3, n_bk, c_bw);

	/* Part 1: left red wall */
	const float lw0[3]={-2,-1.06f,-3.2f}, lw1[3]={-2,2.25f,-3.2f}, lw2[3]={-2,2.25f,2.06f}, lw3[3]={-2,-1.06f,2.06f}, n_r[3]={1,0,0};
	const float c_red[4]={0.84f,0.22f,0.18f,0.55f};
	hm_push_quad(&parts[1], lw0, lw1, lw2, lw3, n_r, c_red);

	/* Part 2: right green wall */
	const float rw0[3]={2,-1.06f,2.06f}, rw1[3]={2,2.25f,2.06f}, rw2[3]={2,2.25f,-3.2f}, rw3[3]={2,-1.06f,-3.2f}, n_l[3]={-1,0,0};
	const float c_grn[4]={0.18f,0.78f,0.28f,0.55f};
	hm_push_quad(&parts[2], rw0, rw1, rw2, rw3, n_l, c_grn);

	/* Part 3: gold box */
	const float c_gld[4]={0.90f,0.72f,0.22f,0.25f};
	hm_push_box(&parts[3], -0.62f, -0.55f, 0.55f, 0.42f, 0.45f, 0.42f, c_gld);

	/* Part 4: cyan octahedron */
	const float c_cyn[4]={0.22f,0.58f,0.92f,0.15f};
	hm_push_octa(&parts[4], 0.65f, -0.35f, 0.42f, 0.48f, c_cyn);

	if (rt_alloc_list(c, &st->alloc, &st->cl))
		goto fail_meshes;

	D3D12_RAYTRACING_INSTANCE_DESC insts[5];
	memset(insts, 0, sizeof(insts));
	for (int i = 0; i < 5; i++) {
		st->vcounts[i] = parts[i].count;
		if (rt_upload(c, parts[i].v, (UINT64)parts[i].count * sizeof(struct h_vert), &st->vbs[i]))
			goto fail_meshes;
		D3D12_RAYTRACING_GEOMETRY_DESC g;
		memset(&g, 0, sizeof(g));
		g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
		g.Triangles.VertexCount = parts[i].count;
		g.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->vbs[i]);
		g.Triangles.VertexBuffer.StrideInBytes = sizeof(struct h_vert);

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS ib = { 0 };
		ib.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		ib.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		ib.NumDescs = 1; ib.pGeometryDescs = &g;
		if (rt_bench_alloc_as(c, &ib, &st->blas[i]))
			goto fail_meshes;

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
		bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->blas[i].buf);
		bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->blas[i].scratch);
		bd.Inputs = ib;
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &bd, 0, NULL);
		rt_uav_barrier(st->cl, st->blas[i].buf);

		rt_set_identity_3x4(insts[i].Transform);
		insts[i].InstanceID = (UINT)i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(st->blas[i].buf);
	}
	for (int i = 0; i < 5; i++) { free(parts[i].v); parts[i].v = NULL; }

	if (rt_upload(c, insts, sizeof(insts), &st->inst_buf))
		return 1;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_t = { 0 };
	in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_t.NumDescs = 5;
	in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(st->inst_buf);
	if (rt_bench_alloc_as(c, &in_t, &st->tlas))
		return 1;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td = { 0 };
	td.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	td.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.scratch);
	td.Inputs = in_t;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &td, 0, NULL);
	rt_uav_barrier(st->cl, st->tlas.buf);
	if (rt_run_list(c, st->cl, "hybrid_init_as"))
		return 1;

	D3D12_CLEAR_VALUE cv_f32 = { DXGI_FORMAT_R32G32B32A32_FLOAT, { { 0, 0, 0, 0 } } };
	D3D12_CLEAR_VALUE cv_f16 = { DXGI_FORMAT_R16G16B16A16_FLOAT, { { 0, 0, 0, 0 } } };
	D3D12_CLEAR_VALUE cv_u8  = { DXGI_FORMAT_R8G8B8A8_UNORM, { { 0, 0, 0, 1 } } };
	D3D12_CLEAR_VALUE cv_d32 = { DXGI_FORMAT_D32_FLOAT, { .DepthStencil = { 1.0f, 0 } } };
	if (make_tex2d(c, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
		       D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_f32, &st->g_pos) ||
	    make_tex2d(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
		       D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_f16, &st->g_norm) ||
	    make_tex2d(c, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
		       D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_u8, &st->g_alb) ||
	    make_tex2d(c, w, h, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
		       D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_d32, &st->depth_buf) ||
	    make_tex2d(c, w, h, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &st->rt_sh) ||
	    make_tex2d(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &st->rt_refl) ||
	    make_tex2d(c, w, h, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &st->rt_ao) ||
	    rt_buf(c, &rt_default_heap, (UINT64)st->out_w * st->out_h * 4,
		   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->out_buf) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &st->gbuf_cb) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &st->hyb_cb) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &st->den_cb))
		return 1;

	D3D12_DESCRIPTOR_HEAP_DESC rhd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, 0, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC dhd = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, 0, 0 };
	D3D12_DESCRIPTOR_HEAP_DESC shd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, st->heap_entries,
					   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	RT_CHECK("RTVHeap", ID3D12Device_CreateDescriptorHeap(c->dev, &rhd, &IID_ID3D12DescriptorHeap, (void **)&st->rtv_heap));
	RT_CHECK("DSVHeap", ID3D12Device_CreateDescriptorHeap(c->dev, &dhd, &IID_ID3D12DescriptorHeap, (void **)&st->dsv_heap));
	RT_CHECK("SRVHeap", ID3D12Device_CreateDescriptorHeap(c->dev, &shd, &IID_ID3D12DescriptorHeap, (void **)&st->srv_heap));
	st->rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	st->srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

	D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(st->rtv_heap);
	ID3D12Resource *rts[3] = { st->g_pos, st->g_norm, st->g_alb };
	for (UINT i = 0; i < 3; i++) {
		D3D12_CPU_DESCRIPTOR_HANDLE dst = { rtv0.ptr + (SIZE_T)i * st->rtv_inc };
		ID3D12Device_CreateRenderTargetView(c->dev, rts[i], NULL, dst);
	}
	ID3D12Device_CreateDepthStencilView(c->dev, st->depth_buf, NULL,
					    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(st->dsv_heap));

	D3D12_CPU_DESCRIPTOR_HANDLE scpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(st->srv_heap);
	ID3D12Resource *srvs[6] = { st->g_pos, st->g_norm, st->g_alb, st->rt_sh, st->rt_refl, st->rt_ao };
	DXGI_FORMAT sfmts[6] = {
		DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM,
		DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_FLOAT
	};
	for (UINT i = 0; i < 6; i++) {
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		memset(&sv, 0, sizeof(sv));
		sv.Format = sfmts[i];
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Texture2D.MipLevels = 1;
		D3D12_CPU_DESCRIPTOR_HANDLE dst = { scpu.ptr + (SIZE_T)i * st->srv_inc };
		ID3D12Device_CreateShaderResourceView(c->dev, srvs[i], &sv, dst);
	}
	ID3D12Resource *uavs[3] = { st->rt_sh, st->rt_refl, st->rt_ao };
	DXGI_FORMAT ufmts[3] = { DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16_FLOAT };
	for (UINT i = 0; i < 3; i++) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		memset(&uv, 0, sizeof(uv));
		uv.Format = ufmts[i];
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		D3D12_CPU_DESCRIPTOR_HANDLE dst = { scpu.ptr + (SIZE_T)(6u + i) * st->srv_inc };
		ID3D12Device_CreateUnorderedAccessView(c->dev, uavs[i], NULL, &uv, dst);
	}

	D3D12_ROOT_PARAMETER gp[2];
	memset(gp, 0, sizeof(gp));
	gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; gp[0].Descriptor.ShaderRegister = 0;
	gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; gp[1].Descriptor.ShaderRegister = 0;
	if (rt_make_rs(c, gp, 2, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT, &st->gbuf_rs))
		return 1;
	D3D12_INPUT_ELEMENT_DESC ied[3] = {
		{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT,    0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		{ "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
	};
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
	memset(&gd, 0, sizeof(gd));
	gd.pRootSignature = st->gbuf_rs;
	gd.VS.pShaderBytecode = rt_vs_gbuf; gd.VS.BytecodeLength = sizeof(rt_vs_gbuf);
	gd.PS.pShaderBytecode = rt_ps_gbuf; gd.PS.BytecodeLength = sizeof(rt_ps_gbuf);
	for (int i = 0; i < 3; i++) gd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gd.SampleMask = UINT_MAX;
	gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gd.DepthStencilState.DepthEnable = TRUE;
	gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
	gd.InputLayout.pInputElementDescs = ied; gd.InputLayout.NumElements = 3;
	gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gd.NumRenderTargets = 3;
	gd.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
	gd.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
	gd.RTVFormats[2] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
	gd.SampleDesc.Count = 1;
	RT_CHECK("CreateGraphicsPSO(gbuf)",
		 ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&st->gbuf_pso));

	D3D12_DESCRIPTOR_RANGE r_gsrv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1, 0, 0 };
	D3D12_DESCRIPTOR_RANGE r_ruav = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rp[4];
	memset(rp, 0, sizeof(rp));
	rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; rp[0].Descriptor.ShaderRegister = 0;
	rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; rp[1].Descriptor.ShaderRegister = 0;
	rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[2].DescriptorTable.NumDescriptorRanges = 1; rp[2].DescriptorTable.pDescriptorRanges = &r_gsrv;
	rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[3].DescriptorTable.NumDescriptorRanges = 1; rp[3].DescriptorTable.pDescriptorRanges = &r_ruav;
	if (rt_make_rs(c, rp, 4, D3D12_ROOT_SIGNATURE_FLAG_NONE, &st->rt_rs))
		return 1;

	static const WCHAR *const exp_n[6] = {
		L"HybridShadowRG", L"HybridReflRG", L"HybridAoRG",
		L"HybridMiss", L"HybridShadowMiss", L"HybridReflCH",
	};
	D3D12_EXPORT_DESC exps[6] = { { 0 } };
	for (int i = 0; i < 6; i++) exps[i].Name = exp_n[i];
	D3D12_DXIL_LIBRARY_DESC rlib = { { rt_lib_hybrid, sizeof(rt_lib_hybrid) }, 6, exps };
	D3D12_HIT_GROUP_DESC rhg = { L"HitHybridRefl", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"HybridReflCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { st->rt_rs };
	D3D12_STATE_SUBOBJECT rsubs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &rlib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &rhg },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
	};
	D3D12_STATE_OBJECT_DESC rdesc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, rsubs };
	RT_CHECK("CreateStateObject(hybrid)",
		 ID3D12Device5_CreateStateObject(c->dev5, &rdesc, &IID_ID3D12StateObject, (void **)&st->rt_so));
	RT_CHECK("QI SOProps(hybrid)",
		 ID3D12StateObject_QueryInterface(st->rt_so, &IID_ID3D12StateObjectProperties, (void **)&st->rt_props));
	const WCHAR *ms_n[2] = { L"HybridMiss", L"HybridShadowMiss" };
	const WCHAR *hg_n[1] = { L"HitHybridRefl" };
	if (rt_fill_sbt(c, st->rt_props, &exp_n[0], NULL, 0, 1, &st->rg_sh) ||
	    rt_fill_sbt(c, st->rt_props, &exp_n[1], NULL, 0, 1, &st->rg_rf) ||
	    rt_fill_sbt(c, st->rt_props, &exp_n[2], NULL, 0, 1, &st->rg_ao) ||
	    rt_fill_sbt(c, st->rt_props, ms_n, NULL, 0, 2, &st->ms_sbt) ||
	    rt_fill_sbt(c, st->rt_props, hg_n, NULL, 0, 1, &st->hg_sbt))
		return 1;

	D3D12_DESCRIPTOR_RANGE r_dsrv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 6, 0, 0, 0 };
	D3D12_ROOT_PARAMETER dp[3];
	memset(dp, 0, sizeof(dp));
	dp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; dp[0].Descriptor.ShaderRegister = 0;
	dp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	dp[1].DescriptorTable.NumDescriptorRanges = 1; dp[1].DescriptorTable.pDescriptorRanges = &r_dsrv;
	dp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; dp[2].Descriptor.ShaderRegister = 0;
	if (rt_make_rs(c, dp, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, &st->den_rs))
		return 1;
	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd;
	memset(&cpd, 0, sizeof(cpd));
	cpd.pRootSignature = st->den_rs;
	cpd.CS.pShaderBytecode = rt_cs_denoise;
	cpd.CS.BytecodeLength = sizeof(rt_cs_denoise);
	RT_CHECK("CreateComputePSO(denoise)",
		 ID3D12Device_CreateComputePipelineState(c->dev, &cpd, &IID_ID3D12PipelineState, (void **)&st->den_pso));
	return 0;

fail_meshes:
	for (int i = 0; i < 5; i++) free(parts[i].v);
	return 1;
}

int rt_hybrid_run_frame(struct rt_hybrid_state *st, UINT frame_idx,
			D3D12_GPU_VIRTUAL_ADDRESS tlas_va, const char *label)
{
	float t = (float)frame_idx * 0.03f;
	float eye[3] = { 0.25f * sinf(t), 0.35f, -2.55f };
	float at[3] = { 0.0f, -0.25f, 0.50f };
	float light[4] = { 0.15f + 0.35f * sinf(t * 0.7f), 1.45f, 0.25f, 1.0f };

	struct gbuf_cb_data gcb;
	memset(&gcb, 0, sizeof(gcb));
	build_view_proj(eye, at, (float)st->w / (float)st->h, gcb.view_proj);
	memcpy(gcb.light_pos, light, sizeof(light));
	void *p = NULL;
	ID3D12Resource_Map(st->gbuf_cb, 0, NULL, &p); memcpy(p, &gcb, sizeof(gcb)); ID3D12Resource_Unmap(st->gbuf_cb, 0, NULL);

	struct hybrid_cb_data hcb;
	hcb.cam_pos[0]=eye[0]; hcb.cam_pos[1]=eye[1]; hcb.cam_pos[2]=eye[2]; hcb.cam_pos[3]=1.0f;
	memcpy(hcb.light_pos, light, sizeof(light));
	hcb.dims[0]=st->w; hcb.dims[1]=st->h; hcb.dims[2]=frame_idx; hcb.dims[3]=st->mode;
	ID3D12Resource_Map(st->hyb_cb, 0, NULL, &p); memcpy(p, &hcb, sizeof(hcb)); ID3D12Resource_Unmap(st->hyb_cb, 0, NULL);

	struct denoise_cb_data dcb;
	memcpy(dcb.light_pos, light, sizeof(light));
	dcb.dims[0]=st->w; dcb.dims[1]=st->h; dcb.dims[2]=st->out_w; dcb.dims[3]=st->mode;
	ID3D12Resource_Map(st->den_cb, 0, NULL, &p); memcpy(p, &dcb, sizeof(dcb)); ID3D12Resource_Unmap(st->den_cb, 0, NULL);

	RT_CHECK("Reset(alloc)", ID3D12CommandAllocator_Reset(st->alloc));
	RT_CHECK("Reset(cl)", ID3D12GraphicsCommandList4_Reset(st->cl, st->alloc, NULL));

	D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(st->rtv_heap);
	D3D12_CPU_DESCRIPTOR_HANDLE rtvs[3] = {
		rtv0,
		{ rtv0.ptr + st->rtv_inc },
		{ rtv0.ptr + (SIZE_T)2 * st->rtv_inc },
	};
	D3D12_CPU_DESCRIPTOR_HANDLE dsv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(st->dsv_heap);
	float clr0[4] = { 0, 0, 0, 0 }, clr2[4] = { 0, 0, 0, 1 };
	ID3D12GraphicsCommandList4_ClearRenderTargetView(st->cl, rtvs[0], clr0, 0, NULL);
	ID3D12GraphicsCommandList4_ClearRenderTargetView(st->cl, rtvs[1], clr0, 0, NULL);
	ID3D12GraphicsCommandList4_ClearRenderTargetView(st->cl, rtvs[2], clr2, 0, NULL);
	ID3D12GraphicsCommandList4_ClearDepthStencilView(st->cl, dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, NULL);

	D3D12_VIEWPORT vp = { 0, 0, (float)st->w, (float)st->h, 0.0f, 1.0f };
	D3D12_RECT sc = { 0, 0, (LONG)st->w, (LONG)st->h };
	ID3D12GraphicsCommandList4_SetGraphicsRootSignature(st->cl, st->gbuf_rs);
	ID3D12GraphicsCommandList4_SetPipelineState(st->cl, st->gbuf_pso);
	ID3D12GraphicsCommandList4_RSSetViewports(st->cl, 1, &vp);
	ID3D12GraphicsCommandList4_RSSetScissorRects(st->cl, 1, &sc);
	ID3D12GraphicsCommandList4_OMSetRenderTargets(st->cl, 3, rtvs, FALSE, &dsv);
	ID3D12GraphicsCommandList4_IASetPrimitiveTopology(st->cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(st->cl, 0, ID3D12Resource_GetGPUVirtualAddress(st->gbuf_cb));
	ID3D12GraphicsCommandList4_SetGraphicsRootShaderResourceView(st->cl, 1, tlas_va);
	for (int i = 0; i < 5; i++) {
		D3D12_VERTEX_BUFFER_VIEW vbv = {
			ID3D12Resource_GetGPUVirtualAddress(st->vbs[i]),
			st->vcounts[i] * (UINT)sizeof(struct h_vert),
			(UINT)sizeof(struct h_vert)
		};
		ID3D12GraphicsCommandList4_IASetVertexBuffers(st->cl, 0, 1, &vbv);
		ID3D12GraphicsCommandList4_DrawInstanced(st->cl, st->vcounts[i], 1, 0, 0);
	}

	rt_transition(st->cl, st->g_pos, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	rt_transition(st->cl, st->g_norm, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	rt_transition(st->cl, st->g_alb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	ID3D12DescriptorHeap *heaps[1] = { st->srv_heap };
	D3D12_GPU_DESCRIPTOR_HANDLE sgpu = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(st->srv_heap);
	D3D12_GPU_DESCRIPTOR_HANDLE ugpu = { sgpu.ptr + (UINT64)6 * st->srv_inc };
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(st->cl, 1, heaps);
	ID3D12GraphicsCommandList4_SetPipelineState1(st->cl, st->rt_so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(st->cl, st->rt_rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(st->cl, 0, tlas_va);
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(st->cl, 1, ID3D12Resource_GetGPUVirtualAddress(st->hyb_cb));
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(st->cl, 2, sgpu);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(st->cl, 3, ugpu);

	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->ms_sbt);
	dr.MissShaderTable.SizeInBytes = 2 * RT_SBT_STRIDE;
	dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->hg_sbt);
	dr.HitGroupTable.SizeInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = st->w; dr.Height = st->h; dr.Depth = 1;

	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg_sh);
	ID3D12GraphicsCommandList4_DispatchRays(st->cl, &dr);
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg_rf);
	ID3D12GraphicsCommandList4_DispatchRays(st->cl, &dr);
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg_ao);
	ID3D12GraphicsCommandList4_DispatchRays(st->cl, &dr);

	rt_transition(st->cl, st->rt_sh, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	rt_transition(st->cl, st->rt_refl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	rt_transition(st->cl, st->rt_ao, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	ID3D12GraphicsCommandList4_SetPipelineState(st->cl, st->den_pso);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(st->cl, st->den_rs);
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(st->cl, 0, ID3D12Resource_GetGPUVirtualAddress(st->den_cb));
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(st->cl, 1, sgpu);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(st->cl, 2, ID3D12Resource_GetGPUVirtualAddress(st->out_buf));
	ID3D12GraphicsCommandList4_Dispatch(st->cl, (st->w + 7u) / 8u, (st->h + 7u) / 8u, 1);
	rt_uav_barrier(st->cl, st->out_buf);

	rt_transition(st->cl, st->g_pos, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
	rt_transition(st->cl, st->g_norm, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
	rt_transition(st->cl, st->g_alb, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
	rt_transition(st->cl, st->rt_sh, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	rt_transition(st->cl, st->rt_refl, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	rt_transition(st->cl, st->rt_ao, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	return rt_run_list(st->c, st->cl, label);
}

int case_rt_hybrid_frame(struct rt_ctx *c)
{
	struct rt_hybrid_state st;
	UINT *px = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: DXR 1.1 required for inline RayQuery in pixel shader\n");
		return 1;
	}
	if (rt_hybrid_init(c, 128, 64, 0, 64, &st))
		goto out;
	if (rt_hybrid_run_frame(&st, 0, ID3D12Resource_GetGPUVirtualAddress(st.tlas.buf), "rt_hybrid_frame"))
		goto out;

	px = (UINT *)malloc((size_t)st.out_w * st.out_h * sizeof(UINT));
	if (!px || rt_readback(c, st.out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			       (UINT64)st.out_w * st.out_h * 4, px))
		goto out;

	UINT q_lit[4] = { 0, 0, 0, 0 };
	for (UINT y = 0; y < st.out_h; y++) {
		for (UINT x = 0; x < st.out_w; x++) {
			UINT q = (x >= st.w ? 1u : 0u) + (y >= st.h ? 2u : 0u);
			UINT p = px[y * st.out_w + x];
			UINT r = p & 255u, g = (p >> 8) & 255u, b = (p >> 16) & 255u;
			if (r > 60 || g > 60 || b > 60) q_lit[q]++;
		}
	}
	char sum[128];
	snprintf(sum, sizeof(sum), "res=%ux%u quad_view=%ux%u lit=%u,%u,%u,%u",
		 st.w, st.h, st.out_w, st.out_h, q_lit[0], q_lit[1], q_lit[2], q_lit[3]);
	rt_eng_save_out(c, "rt_hybrid_frame", st.out_w, st.out_h, px, sum);
	printf("  rt_hybrid_frame: %s\n", sum);
	if (q_lit[0] < 1000 || q_lit[1] < 1000 || q_lit[2] < 1000 || q_lit[3] < 1000) {
		printf("  FAIL: one or more hybrid quadrants rendered empty\n");
		goto out;
	}
	rc = 0;
out:
	free(px);
	rt_hybrid_free(&st);
	return rc;
}
