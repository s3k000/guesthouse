// SPDX-License-Identifier: MIT
//
// Fullscreen tone-mapping pixel shader (ps_6_0) for d3d12rt window:
// reads linear HDR float4 accumulation buffer via root SRV and outputs
// Reinhard tone-mapped + gamma-2.2 RGBA to the DXGI swap chain RTV.

StructuredBuffer<float4> gAccum : register(t0);

cbuffer ToneCB : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gPad0;
	uint gPad1;
};

float4 ps_main(float4 pos : SV_Position) : SV_Target0
{
	uint x = min((uint)pos.x, gWidth > 0u ? gWidth - 1u : 0u);
	uint y = min((uint)pos.y, gHeight > 0u ? gHeight - 1u : 0u);
	float3 c = max(gAccum[y * gWidth + x].rgb, float3(0.0f, 0.0f, 0.0f));
	c = c / (1.0f + c);
	c = pow(c, float3(1.0f / 2.2f, 1.0f / 2.2f, 1.0f / 2.2f));
	return float4(saturate(c), 1.0f);
}
