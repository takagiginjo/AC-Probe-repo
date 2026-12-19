#pragma once
inline constexpr char kShader[] = R"HLSL(
Texture2D<float> sceneDepth : register(t0);
Texture2D<float4> sceneColor : register(t1);
Texture2D<float2> nativeVelocity : register(t3);
SamplerState sceneSampler : register(s1);
SamplerState velocitySampler : register(s3);
cbuffer GameConstants : register(b0) { float4 game[7]; };
cbuffer Controls : register(b13) {
    float strength; float maxPixels; float sampleCount; float mode;
    float nativeMask; float autoFlow; float depthReject; float haveDepth;
    float shutterSoftness; float lengthScale; float2 spare;
};
float2 decode(float2 uv) {
    float2 signedValue = nativeVelocity.SampleLevel(velocitySampler, saturate(uv), 0) * 2.0 - 1.0;
    // UNORM8 cannot represent exactly 0.5; remove its one-code neutral error.
    signedValue = sign(signedValue) * max(abs(signedValue) - (1.001 / 255.0), 0.0);
    return signedValue * game[6].y;
}
float zAt(float2 uv, uint2 dim) {
    int2 px = min(int2(saturate(uv) * dim), int2(dim) - 1);
    return sceneDepth.Load(int3(px, 0));
}
float4 mainPS(float4 pos : SV_Position) : SV_Target {
    uint w,h;
    sceneColor.GetDimensions(w,h);
    float2 dim = float2(w,h);
    float2 uv = pos.xy / dim;
    float4 center = sceneColor.SampleLevel(sceneSampler,uv,0);
    float2 nativeUV = decode(uv);
    if(mode > 3.5) return float4(saturate(center.aaa),1);
    if(mode > 2.5) {
        float2 px = nativeUV*dim;
        return float4(saturate(0.5 + px / 32.0), saturate(length(px)/32.0),1);
    }
    float centerProtection = lerp(1.0, saturate(center.a), saturate(nativeMask));
    if(mode < 1.5 || strength <= 0.0 || centerProtection < 0.001)
        return float4(center.rgb,1);
    float2 motionUV = nativeUV * strength * lengthScale;
    float pixels = length(motionUV*dim);
    if(pixels < 0.20) return float4(center.rgb,1);
    motionUV *= min(1.0, maxPixels / max(pixels, 1e-5));
    int n = sampleCount > 12 ? 16 : 8;
    float centerDepth = 0;
    if(haveDepth > 0.5 && depthReject > 0.0) centerDepth=zAt(uv,uint2(w,h));
    float3 sum = 0;
    float weightSum = 0;
    float nativeLength = length(nativeUV * dim);
    [loop] for(int i=0;i<n;++i) {
        // Centered deterministic shutter, without one-sided noise/trails.
        float phase = (i+0.5)/n - 0.5;
        float2 suv = uv + motionUV*phase;
        if(any(suv<0) || any(suv>1)) continue;
        float4 tap = sceneColor.SampleLevel(sceneSampler,suv,0);
        float weight = lerp(1.0, saturate(tap.a), saturate(nativeMask));
        // Blend flat and rounded shutter profiles without changing the tap count.
        weight *= lerp(1.0, max(0.08, 1.0-4.0*phase*phase), saturate(shutterSoftness));
        if(autoFlow > 0.0) {
            float delta = length((decode(suv)-nativeUV)*dim);
            float tolerance=2.0+nativeLength*0.35;
            weight *= 1.0-saturate(autoFlow)*smoothstep(tolerance,tolerance*3.5,delta);
        }
        if(haveDepth > 0.5 && depthReject > 0.0) {
            float delta = abs(zAt(suv,uint2(w,h))-centerDepth);
            float edge = smoothstep(0.0003,0.008,delta);
            weight *= 1.0-saturate(depthReject)*edge;
        }
        sum += tap.rgb*weight;
        weightSum += weight;
    }
    // Retain a stable center as a low-weight fallback when there are few valid taps.
    float3 result = (sum+center.rgb*0.25)/max(weightSum+0.25,1e-5);
    return float4(lerp(center.rgb,result,centerProtection),1);
}
)HLSL";
