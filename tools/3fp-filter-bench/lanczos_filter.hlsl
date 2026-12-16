// Isolated copy of the current 3FP Balanced video-scaling filter.
// Keep SampleLanczos3 in sync with FFF.Native/3FP/Render/VideoRenderer.cpp.
cbuffer FilterParams : register(b0) {
    uint SourceWidth;
    uint SourceHeight;
    uint DestinationWidth;
    uint DestinationHeight;
};

Texture2D<float4> Source : register(t0);

float Sinc(float value) {
    value = abs(value);
    if (value < 0.00001) return 1.0;
    const float angle = 3.14159265359 * value;
    return sin(angle) / angle;
}

float Lanczos3Weight(float value) {
    value = abs(value);
    return value >= 3.0 ? 0.0 : Sinc(value) * Sinc(value / 3.0);
}

float4 LoadClamped(int2 coordinate) {
    const int2 dimensions = int2(SourceWidth, SourceHeight);
    return Source.Load(int3(clamp(coordinate, int2(0, 0), dimensions - 1), 0));
}

float4 SampleLanczos3(uint2 outputPixel) {
    const float2 uv = (float2(outputPixel) + 0.5) /
        float2(DestinationWidth, DestinationHeight);
    const float2 position = uv * float2(SourceWidth, SourceHeight) - 0.5;
    const int2 origin = int2(floor(position));
    const float2 fraction = position - float2(origin);
    float4 total = 0.0;
    float weightTotal = 0.0;
    [unroll] for (int y = -2; y <= 3; ++y) {
        const float wy = Lanczos3Weight(float(y) - fraction.y);
        [unroll] for (int x = -2; x <= 3; ++x) {
            const float weight = wy * Lanczos3Weight(float(x) - fraction.x);
            total += LoadClamped(origin + int2(x, y)) * weight;
            weightTotal += weight;
        }
    }
    const float4 filtered = total / max(abs(weightTotal), 0.000001);
    const float4 a = LoadClamped(origin);
    const float4 b = LoadClamped(origin + int2(1, 0));
    const float4 c = LoadClamped(origin + int2(0, 1));
    const float4 d = LoadClamped(origin + int2(1, 1));
    return clamp(filtered, min(min(a, b), min(c, d)), max(max(a, b), max(c, d)));
}

#if defined(FILTER_COMPUTE)
RWTexture2D<float4> Destination : register(u0);

[numthreads(16, 16, 1)]
void CSMain(uint3 dispatchId : SV_DispatchThreadID) {
    if (dispatchId.x >= DestinationWidth || dispatchId.y >= DestinationHeight) return;
    Destination[dispatchId.xy] = SampleLanczos3(dispatchId.xy);
}
#else
float4 VSMain(uint vertexId : SV_VertexID) : SV_Position {
    const float2 position = float2((vertexId << 1) & 2, vertexId & 2);
    return float4(position * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PSMain(float4 position : SV_Position) : SV_Target0 {
    return SampleLanczos3(uint2(position.xy));
}
#endif
