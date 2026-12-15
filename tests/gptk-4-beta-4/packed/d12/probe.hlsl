// SPDX-License-Identifier: MIT
Texture2D<float4> sampled : register(t0);
SamplerState pointSampler : register(s0);
RWTexture2D<float4> typed : register(u0);
RWStructuredBuffer<float4> output : register(u1);

[numthreads(1, 1, 1)]
void SampleCS(uint3 id : SV_DispatchThreadID) {
    output[id.x] = sampled.SampleLevel(pointSampler, float2((id.x + 0.5) / 6, 0.5), 0);
}

[numthreads(1, 1, 1)]
void LoadCS(uint3 id : SV_DispatchThreadID) {
    output[id.x] = typed[id.xy];
}

[numthreads(1, 1, 1)]
void StoreCS() {
    typed[uint2(0,0)] = float4(1,0,0,0);
    typed[uint2(1,0)] = float4(0,1,0,0);
    typed[uint2(2,0)] = float4(0,0,1,0);
    typed[uint2(3,0)] = float4(0,0,0,1);
    typed[uint2(4,0)] = float4(1,0,0,1);
    typed[uint2(5,0)] = float4(11,4,8,15) / 15.0;
}
