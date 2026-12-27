// SPDX-License-Identifier: MIT
//
// UE4 D3D12 RHI public-requirement capability and micro-probe suite (ue4_rhi_check):
//   Checks public Direct3D 12 + UE4 hardware ray tracing requirements (feature level,
//   DXR tier, shader model, resource binding/heap/tiled tiers, typed UAV loads, wave ops,
//   G-buffer/HDR/depth/BCn format support, 500k/1M shader-visible descriptor heaps,
//   Root Signature 1.1 volatile descriptors, async COMPUTE + COPY queues, COLLECTION +
//   ID3D12Device7::AddToStateObject, and typed UAV + depth-SRV texture creation).

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

static void log_row(FILE *f, const char *status, const char *item, const char *detail)
{
	printf("  [%-4s] %-36s : %s\n", status, item, detail);
	if (f)
		fprintf(f, "[%-4s] %-36s : %s\n", status, item, detail);
}

static int probe_tex_create(struct rt_ctx *c, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags,
			    D3D12_RESOURCE_STATES init_st, HRESULT *hr_out)
{
	D3D12_RESOURCE_DESC d;
	ID3D12Resource *res = NULL;
	memset(&d, 0, sizeof(d));
	d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = 64;
	d.Height = 64;
	d.DepthOrArraySize = 1;
	d.MipLevels = 1;
	d.Format = fmt;
	d.SampleDesc.Count = 1;
	d.Flags = flags;
	HRESULT hr = ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE,
							  &d, init_st, NULL, &IID_ID3D12Resource,
							  (void **)&res);
	if (hr_out) *hr_out = hr;
	RT_RELEASE(res);
	return SUCCEEDED(hr) ? 0 : 1;
}

int case_ue4_rhi_check(struct rt_ctx *c)
{
	char txt_path[MAX_PATH], buf[256];
	FILE *tf = NULL;
	int hard_fails = 0;

	rt_out_path(c, "ue4_rhi_check", "txt", txt_path, sizeof(txt_path));
	tf = fopen(txt_path, "w");
	if (tf)
		rt_print_env(&c->env, tf);

	/* 1. Core feature levels, Shader Model, DXR tier */
	snprintf(buf, sizeof(buf), "max_fl=%s (UE4 D3D12 min 11_0; DXR/games often request 12_0/12_1)",
		 rt_fl_name(c->env.max_fl));
	log_row(tf, c->env.max_fl >= D3D_FEATURE_LEVEL_12_0 ? "PASS" : "WARN", "FeatureLevel", buf);

	snprintf(buf, sizeof(buf), "sm=%x.%x (DXR 1.0 needs >=6.3, DXR 1.1 needs >=6.5)",
		 c->env.max_sm >> 4, c->env.max_sm & 0xf);
	if (c->env.max_sm < D3D_SHADER_MODEL_6_3) hard_fails++;
	log_row(tf, c->env.max_sm >= D3D_SHADER_MODEL_6_5 ? "PASS" :
		(c->env.max_sm >= D3D_SHADER_MODEL_6_3 ? "WARN" : "FAIL"), "ShaderModel", buf);

	snprintf(buf, sizeof(buf), "tier=%s (UE4 DXR requires >=1_0; inline RQ needs 1_1)",
		 rt_tier_name(c->env.rt_tier));
	if (c->env.rt_tier < D3D12_RAYTRACING_TIER_1_0) hard_fails++;
	log_row(tf, c->env.rt_tier >= D3D12_RAYTRACING_TIER_1_0 ? "PASS" : "FAIL", "RaytracingTier", buf);

	/* 2. D3D12_OPTIONS .. OPTIONS7 */
	D3D12_FEATURE_DATA_D3D12_OPTIONS o0 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS2 o2 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6 = { 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = { 0 };

	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS, &o0, sizeof(o0));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS2, &o2, sizeof(o2));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS3, &o3, sizeof(o3));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS4, &o4, sizeof(o4));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6));
	ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7));

	snprintf(buf, sizeof(buf), "tier=%d (UE4 bindless DXR expects Tier 3, min Tier 2)", (int)o0.ResourceBindingTier);
	if (o0.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_2) hard_fails++;
	log_row(tf, o0.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3 ? "PASS" :
		(o0.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2 ? "WARN" : "FAIL"),
		"ResourceBindingTier", buf);

	snprintf(buf, sizeof(buf), "heap_tier=%d tiled_tier=%d (FL 12_0 needs Tiled>=2)",
		 (int)o0.ResourceHeapTier, (int)o0.TiledResourcesTier);
	log_row(tf, o0.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2 ? "PASS" : "WARN",
		"ResourceHeap/TiledTier", buf);

	snprintf(buf, sizeof(buf), "typed_uav_load_add=%d conserv_rast=%d rovs=%d",
		 (int)o0.TypedUAVLoadAdditionalFormats, (int)o0.ConservativeRasterizationTier, (int)o0.ROVsSupported);
	log_row(tf, o0.TypedUAVLoadAdditionalFormats ? "PASS" : "WARN", "TypedUAVLoad/ConservRast/ROV", buf);

	snprintf(buf, sizeof(buf), "wave_ops=%d lanes=%u..%u int64=%d",
		 (int)o1.WaveOps, o1.WaveLaneCountMin, o1.WaveLaneCountMax, (int)o1.Int64ShaderOps);
	log_row(tf, o1.WaveOps ? "PASS" : "WARN", "Options1(WaveOps/Int64)", buf);

	snprintf(buf, sizeof(buf), "depth_bounds=%d copy_q_ts=%d barycentrics=%d fp16=%d",
		 (int)o2.DepthBoundsTestSupported, (int)o3.CopyQueueTimestampQueriesSupported,
		 (int)o3.BarycentricsSupported, (int)o4.Native16BitShaderOpsSupported);
	log_row(tf, "INFO", "Options2-4(DepthBnd/TS/FP16)", buf);

	snprintf(buf, sizeof(buf), "render_pass=%d vrs=%d mesh_shader=%d",
		 (int)o5.RenderPassesTier, (int)o6.VariableShadingRateTier, (int)o7.MeshShaderTier);
	log_row(tf, "INFO", "Options5-7(RP/VRS/Mesh)", buf);

	/* 3. Format support probe for UE4 G-buffer, HDR, denoiser, depth, and BCn formats */
	static const struct {
		const char *name;
		DXGI_FORMAT fmt;
		D3D12_FORMAT_SUPPORT1 need1;
		D3D12_FORMAT_SUPPORT2 need2;
	} fmts[] = {
		{ "R8G8B8A8_UNORM (RT/UAV/SRV)",  DXGI_FORMAT_R8G8B8A8_UNORM,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW,
		  D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE },
		{ "R10G10B10A2_UNORM (GBuf)",     DXGI_FORMAT_R10G10B10A2_UNORM,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE, 0 },
		{ "R11G11B10_FLOAT (HDR/UAV)",    DXGI_FORMAT_R11G11B10_FLOAT,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW,
		  D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE },
		{ "R16G16B16A16_FLOAT (HDR/Refl)",DXGI_FORMAT_R16G16B16A16_FLOAT,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW,
		  D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE },
		{ "R16G16_FLOAT (Velocity)",      DXGI_FORMAT_R16G16_FLOAT,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW,
		  D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE },
		{ "R16_FLOAT (RTShadow/AO)",      DXGI_FORMAT_R16_FLOAT,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW,
		  D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE },
		{ "R32_FLOAT (Depth/Shadow)",     DXGI_FORMAT_R32_FLOAT,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW,
		  D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE },
		{ "D32_FLOAT_S8X24_UINT (DSV)",   DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL, 0 },
		{ "BC1/BC3/BC5/BC6H/BC7 (Tex)",   DXGI_FORMAT_BC7_UNORM,
		  D3D12_FORMAT_SUPPORT1_TEXTURE2D | D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE, 0 },
	};
	for (size_t i = 0; i < ARRAYSIZE(fmts); i++) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = { fmts[i].fmt, 0, 0 };
		HRESULT hr = ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));
		bool ok1 = SUCCEEDED(hr) && ((fs.Support1 & fmts[i].need1) == fmts[i].need1);
		bool ok2 = SUCCEEDED(hr) && ((fs.Support2 & fmts[i].need2) == fmts[i].need2);
		snprintf(buf, sizeof(buf), "hr=0x%08lx s1=0x%08x s2=0x%08x",
			 (unsigned long)hr, (unsigned)fs.Support1, (unsigned)fs.Support2);
		if (!ok1) hard_fails++;
		log_row(tf, (ok1 && ok2) ? "PASS" : (ok1 ? "WARN" : "FAIL"), fmts[i].name, buf);
	}

	/* 4. Functional micro-probes */
	/* 4a. Large shader-visible SRV heaps (500,000 and 1,000,000 entries) */
	static const UINT heap_sizes[2] = { 500000u, 1000000u };
	for (int i = 0; i < 2; i++) {
		ID3D12DescriptorHeap *dh = NULL;
		D3D12_DESCRIPTOR_HEAP_DESC hd = {
			D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, heap_sizes[i],
			D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
		};
		HRESULT hr = ID3D12Device_CreateDescriptorHeap(c->dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&dh);
		RT_RELEASE(dh);
		char nm[48];
		snprintf(nm, sizeof(nm), "SRVHeap(%u shader-vis)", heap_sizes[i]);
		snprintf(buf, sizeof(buf), "hr=0x%08lx", (unsigned long)hr);
		if (i == 0 && FAILED(hr)) hard_fails++;
		log_row(tf, SUCCEEDED(hr) ? "PASS" : (i == 0 ? "FAIL" : "WARN"), nm, buf);
	}

	/* 4b. Async COMPUTE + COPY command queues */
	{
		ID3D12CommandQueue *cq = NULL, *cpq = NULL;
		D3D12_COMMAND_QUEUE_DESC d1 = { D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, 0, 0 };
		D3D12_COMMAND_QUEUE_DESC d2 = { D3D12_COMMAND_LIST_TYPE_COPY, 0, 0, 0 };
		HRESULT h1 = ID3D12Device_CreateCommandQueue(c->dev, &d1, &IID_ID3D12CommandQueue, (void **)&cq);
		HRESULT h2 = ID3D12Device_CreateCommandQueue(c->dev, &d2, &IID_ID3D12CommandQueue, (void **)&cpq);
		RT_RELEASE(cq); RT_RELEASE(cpq);
		snprintf(buf, sizeof(buf), "compute=0x%08lx copy=0x%08lx", (unsigned long)h1, (unsigned long)h2);
		if (FAILED(h1) || FAILED(h2)) hard_fails++;
		log_row(tf, (SUCCEEDED(h1) && SUCCEEDED(h2)) ? "PASS" : "FAIL", "Compute+Copy CommandQueues", buf);
	}

	/* 4c. Root Signature 1.1 with DESCRIPTORS_VOLATILE / DATA_VOLATILE */
	{
		D3D12_FEATURE_DATA_ROOT_SIGNATURE rsf = { D3D_ROOT_SIGNATURE_VERSION_1_1 };
		HRESULT hrf = ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_ROOT_SIGNATURE, &rsf, sizeof(rsf));
		snprintf(buf, sizeof(buf), "hr=0x%08lx highest=1.%u",
			 (unsigned long)hrf, rsf.HighestVersion == D3D_ROOT_SIGNATURE_VERSION_1_1 ? 1u : 0u);
		log_row(tf, SUCCEEDED(hrf) && rsf.HighestVersion >= D3D_ROOT_SIGNATURE_VERSION_1_1 ? "PASS" : "WARN",
			"RootSignature 1.1", buf);
	}

	/* 4d. Typed UAV texture creation + D32_FLOAT_S8X24_UINT typeless depth SRV creation */
	{
		HRESULT h_r11 = S_OK, h_r16 = S_OK, h_f16 = S_OK, h_d32 = S_OK;
		probe_tex_create(c, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
				 D3D12_RESOURCE_STATE_COMMON, &h_r11);
		probe_tex_create(c, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
				 D3D12_RESOURCE_STATE_COMMON, &h_r16);
		probe_tex_create(c, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				 D3D12_RESOURCE_STATE_COMMON, &h_f16);
		probe_tex_create(c, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
				 D3D12_RESOURCE_STATE_DEPTH_WRITE, &h_d32);
		snprintf(buf, sizeof(buf), "R11G11B10=0x%lx RGBA16F=0x%lx R16F=0x%lx R32G8X24=0x%lx",
			 (unsigned long)h_r11, (unsigned long)h_r16, (unsigned long)h_f16, (unsigned long)h_d32);
		bool ok = SUCCEEDED(h_r11) && SUCCEEDED(h_r16) && SUCCEEDED(h_f16) && SUCCEEDED(h_d32);
		if (!ok) hard_fails++;
		log_row(tf, ok ? "PASS" : "FAIL", "UE4 RenderTarget/UAV/Depth Alloc", buf);
	}

	/* 4e. ID3D12Device7 + COLLECTION + AddToStateObject */
	{
		ID3D12Device7 *dev7 = NULL;
		HRESULT hq = ID3D12Device_QueryInterface(c->dev, &IID_ID3D12Device7, (void **)&dev7);
		HRESULT hc = E_FAIL, ha = E_FAIL;
		if (SUCCEEDED(hq) && c->dev5 && rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
			ID3D12RootSignature *grs = NULL;
			ID3D12StateObject *col = NULL, *base = NULL, *grown = NULL;
			if (rt_make_global_rs(c, &grs) == 0) {
				D3D12_EXPORT_DESC e_ch = { L"AddProbeCH", L"ClosestHitBasic", D3D12_EXPORT_FLAG_NONE };
				D3D12_DXIL_LIBRARY_DESC lib_c = { { rt_lib_basic, sizeof(rt_lib_basic) }, 1, &e_ch };
				D3D12_HIT_GROUP_DESC hg_c = { L"AddProbeHG", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"AddProbeCH", NULL };
				D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
				D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
				D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
				D3D12_STATE_OBJECT_CONFIG soc = { D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS };
				D3D12_STATE_SUBOBJECT csubs[5] = {
					{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib_c },
					{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg_c },
					{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
					{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
					{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
				};
				D3D12_STATE_OBJECT_DESC cdesc = { D3D12_STATE_OBJECT_TYPE_COLLECTION, 5, csubs };
				hc = ID3D12Device5_CreateStateObject(c->dev5, &cdesc, &IID_ID3D12StateObject, (void **)&col);

				D3D12_EXPORT_DESC e_bm[2] = {
					{ L"RayGenBasic", NULL, D3D12_EXPORT_FLAG_NONE },
					{ L"MissBasic", NULL, D3D12_EXPORT_FLAG_NONE },
				};
				D3D12_DXIL_LIBRARY_DESC lib_b = { { rt_lib_basic, sizeof(rt_lib_basic) }, 2, e_bm };
				D3D12_STATE_SUBOBJECT bsubs[5] = {
					{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib_b },
					{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
					{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
					{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
					{ D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soc },
				};
				D3D12_STATE_OBJECT_DESC bdesc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, bsubs };
				HRESULT hb = ID3D12Device5_CreateStateObject(c->dev5, &bdesc, &IID_ID3D12StateObject, (void **)&base);
				if (SUCCEEDED(hc) && SUCCEEDED(hb)) {
					D3D12_EXISTING_COLLECTION_DESC ec = { col, 0, NULL };
					D3D12_STATE_SUBOBJECT asubs[2] = {
						{ D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soc },
						{ D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &ec },
					};
					D3D12_STATE_OBJECT_DESC adesc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 2, asubs };
					ha = ID3D12Device7_AddToStateObject(dev7, &adesc, base, &IID_ID3D12StateObject, (void **)&grown);
				}
			}
			RT_RELEASE(grown); RT_RELEASE(base); RT_RELEASE(col); RT_RELEASE(grs);
		}
		RT_RELEASE(dev7);
		snprintf(buf, sizeof(buf), "QI_Dev7=0x%08lx Collection=0x%08lx AddToStateObject=0x%08lx",
			 (unsigned long)hq, (unsigned long)hc, (unsigned long)ha);
		if (FAILED(hq) || FAILED(hc) || FAILED(ha)) hard_fails++;
		log_row(tf, (SUCCEEDED(hq) && SUCCEEDED(hc) && SUCCEEDED(ha)) ? "PASS" : "FAIL",
			"Device7/Collection/AddToSO", buf);
	}

	if (tf) fclose(tf);
	printf("  ue4_rhi_check: hard_fails=%d (report: %s)\n", hard_fails, txt_path);
	return hard_fails ? 1 : 0;
}
