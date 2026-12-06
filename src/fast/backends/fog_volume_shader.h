#pragma once

#include <array>
#include <cstdint>

namespace Fast {
inline constexpr uint32_t FogNoiseSide = 64;

inline constexpr auto FogNoise = [] {
    std::array<uint8_t, FogNoiseSide * FogNoiseSide> noise{};
    uint32_t state = 0xe52b7b51u;
    for (auto& value : noise) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        value = static_cast<uint8_t>(state >> 24);
    }
    return noise;
}();

inline constexpr char FogVolumeShader[] = R"hlsl(
#if FOG_MSAA
Texture2DMS<float> worldDepth : register(t0);
#else
Texture2D<float> worldDepth : register(t0);
#endif
Texture2D<float4> fogField : register(t1);
Texture2D<float4> reducedFog : register(t2);
Texture2D<float4> supportRanges : register(t3);
Texture2D<float4> raisedField : register(t4);
Texture2D<float4> upperField : register(t6);
Texture2D<float4> computedLiftField : register(t7);
Texture2D<float> noiseField : register(t8);
Texture2D<float> solarDepth : register(t9);
Texture2D<float> reducedSun : register(t10);
Texture2D<float4> detailField : register(t11);
#if FOG_MSAA
Texture2D<float4> uniformFog : register(t5);
#endif

struct FogLight {
    float4 positionRadius;
    float4 color;
};
SamplerState fogSampler : register(s1);
SamplerState noiseSampler : register(s2);

cbuffer FogConstants : register(b0) {
    float4 cameraEye;
    float4 cameraForward;
    float4 cameraRight;
    float4 cameraUp;
    float4 projectionDepth;
    float4 boundsMin;
    float4 boundsMax;
    float4 fogColor;
    float4 grid;
    float4 viewport;
    float4 support; // x: support ranges, y: raised offset, z: interpolation, w: upper support
    float4 lighting; // x: point light count, y: unoccluded solar control, z: air half height, w: air anisotropy
    float4 atmosphere;
    float4 visual; // x: computed lift, y: texture detail, zw: wind offset
    FogLight lights[6];
    float4 sunProjection[4];
    float4 sunRadiance;
    float4 detailBounds; // x min, z min, x max, z max of the nested fine grid
    float4 detailGrid;   // width, depth, blend band, flow cap in u per cycle (> 0.5 = nested grid on)
    float4 solarStyle;   // x: upper-air sunlight gain, y: shaft strength, z: shaft opening height (world Y)
    float4 upscaleTuning; // x: upscale tolerance mode (gDeveloperTools.FogUpscaleTolerance), y: heatmap (FogUpscaleHeatmap)
    float4 shaftAperture; // shaft opening center X, Z and radius X, Z from the provider's air profile
};

cbuffer FogTemporalConstants : register(b1) {
    float4 low; // width, height, history weight, sample offset
    float4 previousEye;
    float4 previousForward;
    float4 previousRight;
    float4 previousUp;
};

float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}

float NonZero(float v) {
    return abs(v) > 0.00001 ? v : (v < 0.0 ? -0.00001 : 0.00001);
}

float DecodeDepth(float rawDepth) {
    float ndcZ = rawDepth * 2.0 - 1.0;
    float zView = clamp(projectionDepth.z / NonZero(projectionDepth.x - ndcZ * projectionDepth.y),
                        0.0, projectionDepth.w);
    return rawDepth >= 0.999999 || cameraEye.w == 3.0 ? projectionDepth.w : zView;
}

float NearestDepth(int2 pixel) {
#if FOG_MSAA
    uint width, height, samples;
    worldDepth.GetDimensions(width, height, samples);
    float raw = 1.0;
    [loop]
    for (uint i = 0; i < samples; ++i) raw = min(raw, worldDepth.Load(pixel, i));
    return raw;
#else
    return worldDepth.Load(int3(pixel, 0));
#endif
}

#if FOG_MSAA
float2 SamplePosition(float2 position, uint sampleIndex) {
    return floor(position) + 0.5 + worldDepth.GetSamplePosition(sampleIndex);
}
#endif

float3 WorldRay(float2 uv) {
    float2 ndc = float2(2.0 * uv.x - 1.0, 1.0 - 2.0 * uv.y);
    // A unidade do parâmetro t é profundidade de câmera. O comprimento do
    // raio converte o passo em distância de mundo para a atenuação.
    return cameraForward.xyz + cameraRight.xyz * (cameraRight.w * ndc.x) +
           cameraUp.xyz * (cameraUp.w * ndc.y);
}

// Integrated smoothstep lobes. The profile is flat at its feet, crest and top.
float SmoothFogArea(float t) {
    return t * t * t * (1.0 - 0.5 * t);
}

float GroundFogArea(float height) {
    float h = saturate(height);
    const float peak = 0.25;
    return h < peak ? peak * SmoothFogArea(h / peak)
                    : 0.5 - (1.0 - peak) * SmoothFogArea((1.0 - h) / (1.0 - peak));
}

float GroundFogAverage(float height, float rise, float thickness) {
    float h = height / thickness;
    float span = abs(rise) / thickness;
    if (span < 0.001) return 0.76 * smoothstep(0.0, 1.0, min(4.0 * h, (1.0 - h) / 0.75));
    return 0.76 * (GroundFogArea(h + 0.5 * span) - GroundFogArea(h - 0.5 * span)) / span;
}

// The raised band is fog thrown up off the ground: it leaves the floor by support.y and spreads over a column
// RaisedStretch times taller and as many times thinner, so the column keeps its mass while it rises. A copy of the
// ground profile shifted up read as a floating slab instead of rising fog. Keep in sync with kFogRaisedStretch.
static const float RaisedStretch = 2.5;

float WideFogProfile(float height, float rise, float raised, float thickness, float offset,
                     float stretch = RaisedStretch) {
    float ground = GroundFogAverage(height, rise, thickness);
    [branch]
    if (raised > 0.0 && offset > 0.0) {
        ground = lerp(ground, GroundFogAverage(height - offset, rise, thickness * stretch) / stretch, raised);
    }
    return ground * (grid.z / thickness);
}

// Height above the support range the march must still visit: the offset plus the stretched raised column.
float RaisedReach() {
    return support.y > 0.0 ? support.y + (RaisedStretch - 1.0) * grid.z : 0.0;
}

float InterpolateLift(float2 pair) {
    return lerp(pair.x, pair.y, support.z);
}

float SampleBaseLift(float2 uv) {
    [branch]
    if (visual.x > 0.0) return computedLiftField.SampleLevel(fogSampler, uv, 0.0).z;
    return InterpolateLift(raisedField.SampleLevel(fogSampler, uv, 0.0).xy);
}

float LoadBaseLift(int2 cell) {
    [branch]
    if (visual.x > 0.0) return computedLiftField.Load(int3(cell, 0)).z;
    return InterpolateLift(raisedField.Load(int3(cell, 0)).xy);
}

float2 InterpolateUpper(float4 pair) {
    return lerp(pair.xy, pair.zw, support.z);
}

float4 CornerWeights(float2 sampleCell) {
    float2 f = frac(sampleCell);
    float2 inv = 1.0 - f;
    return float4(inv.x * inv.y, f.x * inv.y, inv.x * f.y, f.x * f.y);
}

// One layer per corner is for cliffs. Measured against the layer thickness alone, any ramp the floor grid resolves
// also split, and each corner left a flat sheet at its own height: stacked floating plates down the slope. The gate
// measures the same weighted spread against the cell spacing: a uniform slope s peaks at s*s/4, so the split starts
// around 19 degrees and is full from about 31, while a 100 u step in an 80 u cell saturates a few units from its corner.
float CliffSplitGate(float4 weights, float4 densities, float4 floors, float floorY, float density) {
    float2 spacing = (boundsMax.xz - boundsMin.xz) / max(grid.xy - 1.0, 1.0);
    float4 slope = (floors - floorY) / max(min(spacing.x, spacing.y), 1.0);
    float slopeVariance = dot(weights * densities, slope * slope) / max(density, 0.0001);
    return smoothstep(0.03, 0.09, slopeVariance);
})hlsl"
R"hlsl(

// Floor of each corner's layer once the cell splits. A cell against a wall splits because of the corner on top of
// it, and the corners down on the ramp beside it used to keep one flat sheet each: a saw of teeth along the foot of
// the wall. Corners within half a cell of height of each other are one level and share the floor interpolated
// between them, so only the real jump separates layers.
float4 LevelFloors(float4 weights, float4 densities, float4 floors) {
    float2 spacing = (boundsMax.xz - boundsMin.xz) / max(grid.xy - 1.0, 1.0);
    float level = 0.5 * max(min(spacing.x, spacing.y), 1.0);
    float4 mass = weights * max(densities, 0.0);
    float4 result;
    [unroll]
    for (int j = 0; j < 4; ++j) {
        float4 member = mass * step(abs(floors - floors[j]), level);
        float sum = dot(member, 1.0);
        result[j] = sum > 0.0001 ? dot(member, floors) / sum : floors[j];
    }
    return result;
}

float WideFogDensity(float2 sampleCell, float y, float rise, float density, float floorY, float raised,
                     float thickness, bool limitLift) {
    int2 base = int2(sampleCell);
    int2 end = min(base + 1, int2(grid.xy) - 1);
    float2 a = fogField.Load(int3(base, 0)).xy;
    float2 b = fogField.Load(int3(end.x, base.y, 0)).xy;
    float2 c = fogField.Load(int3(base.x, end.y, 0)).xy;
    float2 d = fogField.Load(int3(end, 0)).xy;
    float4 densities = float4(a.x, b.x, c.x, d.x);
    float4 floors = float4(a.y, b.y, c.y, d.y) / max(densities, 0.0001);
    float4 weights = CornerWeights(sampleCell);
    float4 delta = (floors - floorY) / grid.z;
    float variance = dot(weights * densities, delta * delta) / max(density, 0.0001);
    // A distant corner gradually gains influence as the ray crosses a cell boundary.
    float splitWeight = limitLift ? 1.0
                                  : smoothstep(0.18 * 0.18, 0.33 * 0.33, variance) *
                                        CliffSplitGate(weights, densities, floors, floorY, density);
    if (splitWeight <= 0.0) {
        return density * WideFogProfile(y - floorY, rise, raised, thickness, support.y);
    }

    // Blend optical density after evaluating each support height. Blending the heights first
    // creates a sloped fog sheet between the lower ground and the platform.
    float4 raisedCorners = 0.0;
    [branch]
    if (raised > 0.0) {
        raisedCorners = float4(LoadBaseLift(base), LoadBaseLift(int2(end.x, base.y)),
                               LoadBaseLift(int2(base.x, end.y)), LoadBaseLift(end));
    }
    floors = LevelFloors(weights, densities, floors);
    float4 layers;
    [unroll]
    for (int j = 0; j < 4; ++j) {
        float offset = support.y;
        float stretch = RaisedStretch;
        [branch]
        if (limitLift && raisedCorners[j] > 0.0) {
            int2 corner = int2((j & 1) ? end.x : base.x, (j & 2) ? end.y : base.y);
            float2 upper = InterpolateUpper(upperField.Load(int3(corner, 0)));
            if (upper.x > 0.0001) {
                float available = upper.y / upper.x - floors[j] - thickness;
                offset = clamp(available, 0.0, support.y);
                // Under a platform the column only grows as far as the gap allows: it must not cross the floor above.
                stretch = clamp((available + thickness - offset) / thickness, 1.0, RaisedStretch);
            }
        }
        layers[j] = clamp(densities[j], 0.0, 1.5) * WideFogProfile(y - floors[j], rise, raisedCorners[j],
                                                                 thickness, offset, stretch);
    }
    float splitDensity = dot(weights, layers);
    if (splitWeight >= 1.0) return splitDensity;
    float joinedDensity = density * WideFogProfile(y - floorY, rise, raised, thickness, support.y);
    return lerp(joinedDensity, splitDensity, splitWeight);
}

float UpperFogDensity(float2 sampleCell, float2 textureUv, float y, float rise, float thickness, bool split) {
    float raised = 0.0;
    [branch]
    if (support.y > 0.0) raised = InterpolateLift(raisedField.SampleLevel(fogSampler, textureUv, 0.0).zw);
    [branch]
    if (!split) {
        float2 cell = InterpolateUpper(upperField.SampleLevel(fogSampler, textureUv, 0.0));
        return cell.x * WideFogProfile(y - cell.y / max(cell.x, 0.0001), rise, raised, thickness, support.y);
    }
    int2 base = int2(sampleCell);
    int2 end = min(base + 1, int2(grid.xy) - 1);
    float2 a = InterpolateUpper(upperField.Load(int3(base, 0)));
    float2 b = InterpolateUpper(upperField.Load(int3(end.x, base.y, 0)));
    float2 c = InterpolateUpper(upperField.Load(int3(base.x, end.y, 0)));
    float2 d = InterpolateUpper(upperField.Load(int3(end, 0)));
    float4 density = float4(a.x, b.x, c.x, d.x);
    float4 floorY = float4(a.y, b.y, c.y, d.y) / max(density, 0.0001);
    float4 raisedCorners = 0.0;
    [branch]
    if (raised > 0.0) {
        raisedCorners = float4(InterpolateLift(raisedField.Load(int3(base, 0)).zw),
                               InterpolateLift(raisedField.Load(int3(end.x, base.y, 0)).zw),
                               InterpolateLift(raisedField.Load(int3(base.x, end.y, 0)).zw),
                               InterpolateLift(raisedField.Load(int3(end, 0)).zw));
    }
    float4 layers;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        layers[i] = density[i] * WideFogProfile(y - floorY[i], rise, raisedCorners[i], thickness, support.y);
    }
    return dot(CornerWeights(sampleCell), layers);
}

float AirFogArea(float height) {
    float x = clamp(height, -1.0, 1.0);
    float x2 = x * x;
    return x * (1.0 - (2.0 / 3.0) * x2 + 0.2 * x2 * x2);
}

float AirFogDensity(float2 textureUv, float y, float rise) {
    float2 cell = InterpolateUpper(upperField.SampleLevel(fogSampler, textureUv, 0.0));
    if (cell.x <= 0.0001) return 0.0;
    float center = cell.y / cell.x + 0.5 * grid.z;
    float halfHeight = lighting.z;
    float height = (y - center) / halfHeight;
    float span = abs(rise) / halfHeight;
    float profile;
    if (span < 0.01) {
        float centerWeight = saturate(1.0 - height * height);
        profile = centerWeight * centerWeight;
    } else {
        profile = max(0.0, (AirFogArea(height + 0.5 * span) - AirFogArea(height - 0.5 * span)) / span);
    }
    // Match the vertical integral of the former support layer (0.38 * grid.z).
    return cell.x * profile * ((0.38 * 15.0 / 16.0) * grid.z / halfHeight);
}

float FogDetail(float2 p) {
    float2 f = frac(p);
    float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float2 uv = (floor(p) + u + 0.5) / 64.0;
    return 2.0 * noiseField.SampleLevel(noiseSampler, uv, 0.0) - 1.0;
}

float2 RotCloud(float2 p) {
    return float2(0.857 * p.x - 0.515 * p.y, 0.515 * p.x + 0.857 * p.y);
}

float2 RotDetail(float2 p) {
    return float2(0.545 * p.x + 0.839 * p.y, -0.839 * p.x + 0.545 * p.y);
}

// Ambient drift shown by the flow map: the compute transport's face wind (16, 5) u/s, exaggerated so the
// slow ground current is visible while walking.
static const float2 FogFlowWind = float2(16.0, 5.0) * 2.2;

// RFC 0034 (draft): a submitter that sends the nested grid also sends full surface velocities, ambient wind
// included, so the fixed drift above would count the wind twice (and in a fixed direction).
float2 AmbientFlowWind() { return detailGrid.w > 0.5 ? float2(0.0, 0.0) : FogFlowWind; }

// Limitar a variacao local entre nos vizinhos evita dobras na bilinear sem frear o vento uniforme da cena.
static const float FogFlowMaxCellShift = 1.5;

// The reference each node is limited against must not depend on which cell the sample falls in. A per-cell mean
// gives the same node two values on the two sides of an edge: the flow map jumps at every cell border wherever the
// limit acts (the wake behind a walking Link), and the advected detail shows rectangular plates that flicker as the
// wake moves. A 2x2-cell tent of filtered samples is continuous across edges and still follows the uniform wind.
float2 FineFlowReference(float2 fineCell) {
    float2 last = detailGrid.xy - 1.0;
    float2 reference = 0.0;
    [unroll]
    for (int i = 0; i < 4; ++i) {
        float2 tap = clamp(fineCell + float2((i & 1) ? 0.5 : -0.5, (i & 2) ? 0.5 : -0.5), 0.0, last);
        reference += detailField.SampleLevel(fogSampler, (tap + 0.5) / 128.0, 0.0).yz; // FAST_FOG_DETAIL_SIDE
    }
    return 0.25 * reference;
}

float2 FineFlowVelocity(float2 fineCell) {
    float2 cellSize = (detailBounds.zw - detailBounds.xy) / (detailGrid.xy - 1.0);
    float maxDiffSpeed = FogFlowMaxCellShift * min(cellSize.x, cellSize.y) / visual.w;
    int2 base = int2(floor(fineCell));
    float2 fraction = frac(fineCell);
    float2 reference = FineFlowReference(fineCell);
    float2 result = 0.0;
    [unroll]
    for (int z = 0; z < 2; ++z) {
        [unroll]
        for (int x = 0; x < 2; ++x) {
            int2 coord = min(base + int2(x, z), int2(detailGrid.xy) - 1);
            float2 diff = detailField.Load(int3(coord, 0)).yz - reference;
            float scale = maxDiffSpeed / max(length(diff), maxDiffSpeed);
            float2 weight = 1.0 - abs(float2(x, z) - fraction);
            result += (reference + diff * scale) * weight.x * weight.y;
        }
    }
    return result;
}

struct FlowPhases {
    float wA, wB, norm, tA, tB;
    float2 shiftA, shiftB;
};
)hlsl"
R"hlsl(
// visual.z: flow-map clock in cycles, modulo 64 (the noise period). visual.w: seconds per cycle.
// Each phase restarts while its weight is zero and jumps to a new noise offset, so no cycle repeats.
FlowPhases FogFlowPhases() {
    FlowPhases f;
    float s = visual.z;
    float a = frac(s);
    float b = frac(s + 0.5);
    f.wA = 0.5 - 0.5 * cos(6.2831853 * a);
    f.wB = 1.0 - f.wA;
    // Two uncorrelated noises crossfaded lose contrast mid-way; restore the original variance.
    f.norm = rsqrt(max(f.wA * f.wA + f.wB * f.wB, 0.25));
    f.tA = a * visual.w;
    f.tB = b * visual.w;
    float cycleA = floor(s);
    float cycleB = fmod(floor(s + 0.5), 64.0);
    f.shiftA = frac(cycleA * float2(0.7548777, 0.5698403)) * 64.0;
    f.shiftB = frac((cycleB + 0.5) * float2(0.7548777, 0.5698403)) * 64.0;
    return f;
}

// presence: weight of the flowing noise against the static one. A negative value derives it from the speed; the
// nested grid passes the host's per-cell weight (detailField.w), which a weak flow can only move slowly, so the
// pressure answer to Link's first step does not swap the two patterns across the whole window in one tick.
void FlowDetail(float2 world, float2 velocity, float presence, FlowPhases f, float cloudScale, float detailScale,
                float warpScale, float2 warp, out float cloud, out float detail) {
    if (detailGrid.w > 0.5) {
        // Nested grid: cap the detail advection speed so a slash (100+ u/s) does not smear the noise across the
        // hole. detailGrid.w is the cap in u per cycle (speed cap x seconds per cycle), so the speed cap holds
        // whatever the cycle length; the default (~33 u/s, the old 120 u per 72-tick cycle) lets the eddy the
        // slash leaves (15-40 u/s) turn the detail. The density field carries the real motion either way.
        float shift = length(velocity) * visual.w;
        velocity *= min(1.0, detailGrid.w / max(shift, 0.001));
    }
    float flowBlend = presence >= 0.0 ? saturate(presence) : smoothstep(0.05, 0.4, length(velocity));
    float flowCloud = 0.0, flowDetail = 0.0;
    [branch]
    if (flowBlend > 0.0) {
        float2 pA = world - velocity * f.tA;
        float2 pB = world - velocity * f.tB;
        float cloudA = FogDetail(RotCloud(pA * cloudScale) + f.shiftA);
        float cloudB = FogDetail(RotCloud(pB * cloudScale) + f.shiftB);
        float detailA = FogDetail(RotDetail(pA * detailScale) + f.shiftA.yx + float2(7.0, 15.0) +
                                  warpScale * float2(cloudA, -0.7 * cloudA) + warp);
        float detailB = FogDetail(RotDetail(pB * detailScale) + f.shiftB.yx + float2(7.0, 15.0) +
                                  warpScale * float2(cloudB, -0.7 * cloudB) + warp);
        flowCloud = (f.wA * cloudA + f.wB * cloudB) * f.norm;
        flowDetail = (f.wA * detailA + f.wB * detailB) * f.norm;
    }
    float staticCloud = 0.0, staticDetail = 0.0;
    [branch]
    if (flowBlend < 1.0) {
        staticCloud = FogDetail(RotCloud(world * cloudScale));
        staticDetail = FogDetail(RotDetail(world * detailScale) + float2(7.0, 15.0) +
                                 warpScale * float2(staticCloud, -0.7 * staticCloud) + warp);
    }
    cloud = lerp(staticCloud, flowCloud, flowBlend);
    detail = lerp(staticDetail, flowDetail, flowBlend);
}

float WideFogThickness(float2 world) {
    // A stationary envelope on a scale larger than the terrain grid. The column integral
    // stays constant as the height changes across the world.
    float bank = 0.5 + 0.5 * FogDetail(world * 0.0045 + float2(23.0, 19.0));
    return grid.z * lerp(0.77, 1.0, bank);
}

float CompactFogProfile(float height, float thickness, float scale, float topFeather) {
    float top = saturate((thickness - height) / topFeather);
    if (topFeather > 8.0) top = top * top * (3.0 - 2.0 * top);
    return exp(-max(height, 0.0) / scale) * min(saturate(height * 0.125), top);
}

// Compact counterpart of the stretched raised band in WideFogProfile.
float RaisedFogProfile(float height, float thickness, float scale, float topFeather) {
    return CompactFogProfile(height - support.y, thickness * RaisedStretch, scale * RaisedStretch,
                             topFeather * RaisedStretch) / RaisedStretch;
}

float FogFloorAt(float2 xz, float2 textureSize) {
    float2 uv = saturate((xz - boundsMin.xz) / (boundsMax.xz - boundsMin.xz));
    float4 cell = fogField.SampleLevel(fogSampler, (uv * (grid.xy - 1.0) + 0.5) / textureSize, 0.0);
    return cell.y / max(cell.x, 0.0001);
}

)hlsl"
R"hlsl(
float SolarVisibility(float3 samplePosition, uint2 size) {
    float4 world = float4(samplePosition, 1.0);
    float2 uv = float2(dot(world, sunProjection[0]), dot(world, sunProjection[1]));
    float edge = min(min(uv.x, uv.y), min(1.0 - uv.x, 1.0 - uv.y));
    float scale = sunProjection[3].w;
    float receiver = (dot(world, sunProjection[2]) + 1.5 - sunProjection[3].z) * scale;
    if (edge <= 0.0 || receiver <= 0.0 || receiver >= 1.0) return 0.0;
    float coverage = smoothstep(0.0, 0.04, edge);
    if (lighting.y > 0.5) return coverage;

    float2 pixel = uv * size - 0.5;
    int2 base = int2(floor(pixel));
    float2 subpixel = frac(pixel);
    float visibility = 0.0;
    [unroll] for (int y = 0; y < 2; ++y) {
        [unroll] for (int x = 0; x < 2; ++x) {
            int2 coord = clamp(base + int2(x, y), 0, int2(size) - 1);
            float nearest = solarDepth.Load(int3(coord, 0));
            float2 weight = 1.0 - abs(float2(x, y) - subpixel);
            visibility += weight.x * weight.y * (1.0 - smoothstep(0.0, 4.0 * scale, nearest - receiver));
        }
    }
    return visibility * coverage;
}

float CompactVerticalIntegral(float heightA, float heightB, float thickness, float heightScale, float topFeather,
                              float raised, float sceneGap, float tapLength) {
    float vertical = 0.0;
    [unroll]
    for (int tap = 0; tap < 6; ++tap) {
        float u = (tap + 0.5) / 6.0;
        float tapHeight = lerp(heightA, heightB, u);
        float tapProfile = CompactFogProfile(tapHeight, thickness, heightScale, topFeather);
        [flatten]
        if (raised > 0.0) {
            tapProfile = lerp(tapProfile, RaisedFogProfile(tapHeight, thickness, heightScale, topFeather), raised);
        }
        vertical += tapProfile * saturate((sceneGap - tapLength * u) / 10.0);
    }
    return vertical * (1.0 / 6.0);
}

// Opacity, density-weighted depth, scene depth, and the segment end.
float4 March(float3 ray, float zView, float offset, int steps, out float sunlight) {
    sunlight = 0.0;
    float3 invRay = 1.0 / float3(NonZero(ray.x), NonZero(ray.y), NonZero(ray.z));
    float3 t0 = (boundsMin.xyz - cameraEye.xyz) * invRay;
    float3 t1 = (boundsMax.xyz - cameraEye.xyz) * invRay;
    float3 lo = min(t0, t1);
    float3 hi = max(t0, t1);
    float first = max(max(lo.x, lo.y), max(lo.z, 0.0));
    float last = min(min(hi.x, hi.y), min(hi.z, zView));
    if (last <= first) return float4(0.0, 0.0, zView, 0.0);

    float segment = last - first;
    float rayLength = length(ray);
    float extent = max(boundsMax.x - boundsMin.x, boundsMax.z - boundsMin.z);
    // A draw grid of up to 32 cells may span a whole village and still wants the interpolated floor.
    bool wide = grid.x >= 2.0 && extent > 2560.0;
    bool compact = !wide && grid.x >= 2.0 && fogColor.w > 0.0;
    if (wide || compact) {
        steps = wide ? 48 : (extent > 1024.0 ? 80 : 32);
        offset = 0.5;
    }
    float minimumStep = segment / steps;
    float stepSize = minimumStep;
    float integral = 0.0;
    float weightedDepth = 0.0;
    const bool useSun = sunRadiance.w > 0.0;
    const bool airProfile = lighting.z > 0.0;
    uint2 sunSize = 0;
    if (useSun) solarDepth.GetDimensions(sunSize.x, sunSize.y);
    float airSunPhase = 1.0;
    if (useSun && lighting.w > 0.0) {
        // Henyey-Greenstein, normalized against isotropic scattering. The shadow depth axis points toward the sun.
        float g = lighting.w;
        float viewSun = clamp(dot(ray / rayLength, sunProjection[2].xyz), -1.0, 1.0);
        float phase = 1.0 + g * g - 2.0 * g * viewSun;
        airSunPhase = min(4.0, (1.0 - g * g) * rsqrt(phase) / phase);
    }
    if (airProfile) {
        const float beamGain = max(solarStyle.x, 1.0);
        // Keep the shaft legible across the path when the sun is viewed from the side.
        const float phaseFloor = beamGain > 1.0 ? 0.65 : 0.0;
        airSunPhase = max(airSunPhase, phaseFloor) * beamGain;
    }
    const float3 sunDirection = sunProjection[2].xyz;
    const float shaftStrength = solarStyle.y * smoothstep(0.18, 0.48, sunDirection.y);
    const float2 canopySlope = sunDirection.xz / max(sunDirection.y, 0.18);
    float opticalScale = rayLength * cameraForward.w;
    float transmittance = 1.0;
    float travelled = 0.0;
    uint textureWidth, textureHeight;
    fogField.GetDimensions(textureWidth, textureHeight);
    [loop]
    for (int i = 0; i < steps; ++i) {
        if (travelled >= segment) break;
        if (wide || compact) {
            // The reduced pass and the full-resolution edge pass share the same intervals.
            float depth = (first + travelled) * rayLength;
            float stepLength = wide
                ? lerp(26.0, 48.0, fogColor.w > 0.0 ? smoothstep(420.0, 980.0, depth) : 0.0)
                : lerp(10.0, 26.0, smoothstep(160.0, 620.0, depth));
            stepSize = max(stepLength / rayLength, minimumStep);
        }
        float width = max(0.0, min(stepSize, segment - travelled));
        float t = first + travelled + offset * width;
        travelled += width;
        float3 samplePoint = cameraEye.xyz + ray * t;
        float3 inside = min(samplePoint - boundsMin.xyz, boundsMax.xyz - samplePoint);
        float edge = saturate(min(inside.x, inside.z) / boundsMax.w);
        float distance = t * rayLength;
        if (wide) edge = edge * edge * (3.0 - 2.0 * edge);
        float density = 1.0;
        float floorY = boundsMin.y;
        float thickness = boundsMax.y - boundsMin.y;
        float heightScale = boundsMin.w;
        float topFeather = 8.0;
        float wideDensity = 0.0;
        float upperDensity = 0.0;
        float raised = 0.0;
        bool split = wide;
        if (grid.x >= 2.0) {
            float2 fieldUv = saturate((samplePoint.xz - boundsMin.xz) / (boundsMax.xz - boundsMin.xz));
            float2 sampleCell = fieldUv * (grid.xy - 1.0);
            bool hasUpper = support.w > 0.0;
            bool upperInRange = hasUpper;
            bool upperSplit = true;
            if ((wide || compact) && support.x > 0.0) {
                float4 range = supportRanges.Load(int3(int2(sampleCell), 0));
                float halfRise = 0.5 * abs(ray.y * width);
                hasUpper = hasUpper && range.z <= range.w;
                float raisedExtra = compact ? 1.37 * RaisedReach() : RaisedReach();
                float reach = (compact ? 1.40 * grid.z : grid.z) + raisedExtra;
                float upperBottom = airProfile ? range.z + 0.5 * grid.z - lighting.z : range.z;
                float upperTop = range.w + (airProfile ? 0.5 * grid.z + lighting.z : reach);
                upperInRange = hasUpper && samplePoint.y + halfRise > upperBottom &&
                               samplePoint.y - halfRise < upperTop;
                upperSplit = range.w - range.z > 0.5 * grid.z;
                bool baseInRange = range.x <= range.y && samplePoint.y + halfRise > range.x - 2.0 &&
                                   samplePoint.y - halfRise < range.y + reach;
                if (!baseInRange && !upperInRange) continue;
                split = range.y - range.x > 0.36 * grid.z;
            }
            float2 textureUv = (sampleCell + 0.5) / float2(textureWidth, textureHeight);
            float4 cell = fogField.SampleLevel(fogSampler, textureUv, 0.0);
            float2 flowVelocity = cell.zw + AmbientFlowWind();
            float flowPresence = -1.0;
            density = clamp(cell.x, 0.0, 1.5);
            floorY = cell.y / max(cell.x, 0.0001);
            thickness = grid.z;
            // Nested fine grid: density and velocity only. The floor stays with the main grid, so the two
            // resolutions never disagree about the terrain.
            [branch]
            if (detailGrid.w > 0.5) {
                float2 inner = min(samplePoint.xz - detailBounds.xy, detailBounds.zw - samplePoint.xz);
                float fineWeight = saturate(min(inner.x, inner.y) / detailGrid.z);
                [branch]
                if (fineWeight > 0.0) {
                    fineWeight = fineWeight * fineWeight * (3.0 - 2.0 * fineWeight);
                    float2 fineCell = (samplePoint.xz - detailBounds.xy) / (detailBounds.zw - detailBounds.xy) *
                                      (detailGrid.xy - 1.0);
                    float4 fine = detailField.SampleLevel(fogSampler, (fineCell + 0.5) / 128.0, 0.0); // FAST_FOG_DETAIL_SIDE
                    density = lerp(density, clamp(fine.x, 0.0, 1.5), fineWeight);
                    cell.zw = lerp(cell.zw, fine.yz, fineWeight);
                    if (visual.y > 0.0) {
                        // The main grid keeps FlowDetail's speed ramp on its share of the blended velocity, so at rest
                        // the blend band looks as before; the fine share is the host's weight.
                        float mainPresence = smoothstep(0.05, 0.4, length(flowVelocity) * (1.0 - fineWeight));
                        flowVelocity = lerp(flowVelocity, FineFlowVelocity(fineCell), fineWeight);
                        flowPresence = max(mainPresence, fine.w * fineWeight);
                    }
                }
            }
            [branch]
            if (support.y > 0.0) raised = SampleBaseLift(textureUv);
            float wideCloud = 0.0, wideDetail = 0.0, wideWeight = 0.0;
            if (wide) {
                [branch]
                if (visual.y > 0.0) {
                    thickness = WideFogThickness(samplePoint.xz);
                    // Flow map first, so the top of the layer rolls with the same structure that moves below.
                    wideWeight = 1.0 - smoothstep(420.0, 980.0, distance);
                    [branch]
                    if (wideWeight > 0.0) {
                        FlowDetail(samplePoint.xz, flowVelocity, flowPresence, FogFlowPhases(), 0.009, 0.021, 0.4,
                                   0.0, wideCloud, wideDetail);
                        thickness *= 1.0 + wideWeight * (0.26 * wideCloud + 0.12 * wideDetail);
                    }
                }
                bool limitLift = hasUpper && !airProfile && raised > 0.0;
                [branch]
                if (split || limitLift) {
                    wideDensity = WideFogDensity(sampleCell, samplePoint.y, ray.y * width, density, floorY, raised,
                                                thickness, limitLift);
                } else {
                    wideDensity = density * WideFogProfile(samplePoint.y - floorY, ray.y * width, raised,
                                                           thickness, support.y);
                }
            }
            if (compact) {
                // Keep resting banks within 0.65..1.15x so high density does not sprout vertical spikes,
                // while still raising active cut/spin rims pushed into velocity > 0.
                float bankHeight = lerp(0.65, 1.15, smoothstep(0.15, 1.10, density)) +
                                   0.22 * smoothstep(1.05, 1.45, density) * saturate(length(cell.zw) / 45.0);
                thickness *= bankHeight;
                heightScale *= bankHeight;
            }
            [branch]
            if (visual.y > 0.0) {
                // Flow map: the detail travels with the local velocity plus the ambient wind, so the wind
                // and the eddies left by attacks read as motion of the fog instead of a fixed offset.
                float compression = saturate((density - 0.60) * 2.5);
                if (wide) {
                    // Blend near-field structure into the broad layer without changing its mean opacity.
                    wideDensity *= max(0.0, 1.0 + wideWeight * (0.45 * wideCloud + 0.32 * wideDetail +
                                                                 0.48 * compression));
                } else {
                    FlowPhases phases = FogFlowPhases();
                    float detailWeight = 1.0 - smoothstep(160.0, 490.0, distance);
                    float cloud = 0.0, detail = 0.0;
                    [branch]
                    if (detailWeight > 0.0) {
                        FlowDetail(samplePoint.xz, flowVelocity, flowPresence, phases, 0.015, 0.032, 0.45,
                                   float2(0.032, -0.021) * heightScale, cloud, detail);
                    }
                    float ribbon = saturate(0.5 + detailWeight * (0.30 * cloud + 0.16 * detail));
                    // Vary the top across the floor and feather it over more than one sample.
                    float bank = 0.5 + 0.5 * detailWeight * cloud;
                    thickness *= lerp(0.80, 1.0, bank);
                    topFeather = max(8.0, thickness * 0.48);
                    float motion = saturate((abs(cell.z) + abs(cell.w)) / 190.0);
                    density *= lerp(0.68, 1.20, ribbon) * (1.0 + 0.25 * compression);
                    heightScale *= lerp(0.82, 1.16, ribbon) + (0.18 * motion + 0.12 * compression) * ribbon;
                }
            }
            [branch]
            if (upperInRange) {
                if (airProfile)
                    upperDensity = AirFogDensity(textureUv, samplePoint.y, ray.y * width);
                else
                    upperDensity = UpperFogDensity(sampleCell, textureUv, samplePoint.y, ray.y * width, thickness,
                                                   upperSplit);
            }
        }
)hlsl"
R"hlsl(
        float opticalDensity = wideDensity;
        [branch]
        if (!wide) {
            // Average the vertical profile over the height this step crosses, as the wide path does. A single
            // sample per step turns a thin, dense layer into bands that slide when the camera turns.
            float height = samplePoint.y - floorY;
            float rise = ray.y * width;
            float heightA = height - 0.5 * rise;
            float heightB = height + 0.5 * rise;
            // The floor is read at both ends of the step. With one floor per step, consecutive steps over a
            // slope leave gaps or overlaps in height above the ground: stripes at the step spacing that slide
            // with the camera.
            if (grid.x >= 2.0) {
                float3 pointA = cameraEye.xyz + ray * (t - offset * width);
                float3 pointB = pointA + ray * width;
                float2 textureSize = float2(textureWidth, textureHeight);
                heightA = pointA.y - FogFloorAt(pointA.xz, textureSize);
                heightB = pointB.y - FogFloorAt(pointB.xz, textureSize);
            }
            // Fade the last units before the scene surface. Terrain the floor grid cannot resolve (a mound,
            // a ramp, a rock) otherwise cuts the layer with a hard straight line.
            float sceneGap = (zView - (t - offset * width)) * rayLength;
            float tapLength = width * rayLength;
            float vertical = CompactVerticalIntegral(heightA, heightB, thickness, heightScale, topFeather, raised,
                                                     sceneGap, tapLength);
            [branch]
            if (grid.x >= 2.0 && split) {
                float2 cliffCell = saturate((samplePoint.xz - boundsMin.xz) / (boundsMax.xz - boundsMin.xz)) *
                                   (grid.xy - 1.0);
                int2 base = int2(cliffCell);
                int2 end = min(base + 1, int2(grid.xy) - 1);
                float2 a = fogField.Load(int3(base, 0)).xy;
                float2 b = fogField.Load(int3(end.x, base.y, 0)).xy;
                float2 c = fogField.Load(int3(base.x, end.y, 0)).xy;
                float2 d = fogField.Load(int3(end, 0)).xy;
                float4 densities = float4(a.x, b.x, c.x, d.x);
                float4 floors = float4(a.y, b.y, c.y, d.y) / max(densities, 0.0001);
                float4 weights = CornerWeights(cliffCell);
                float coarseDensity = dot(weights, densities);
                float4 delta = (floors - floorY) / grid.z;
                float variance = dot(weights * densities, delta * delta) / max(coarseDensity, 0.0001);
                float splitWeight = smoothstep(0.18 * 0.18, 0.33 * 0.33, variance) *
                                    CliffSplitGate(weights, densities, floors, floorY, coarseDensity);
                [branch]
                if (splitWeight > 0.0) {
                    float4 cornerMass = weights * clamp(densities, 0.0, 1.5);
                    float massSum = dot(cornerMass, 1.0);
                    float splitVertical = 0.0;
                    if (massSum > 0.0001) {
                        float baseY = samplePoint.y - 0.5 * rise;
                        float4 levels = LevelFloors(weights, densities, floors);
                        float4 cornerVerticals = 0.0;
                        [unroll]
                        for (int j = 0; j < 4; ++j) {
                            if (cornerMass[j] > 0.0) {
                                float cornerA = baseY - levels[j];
                                cornerVerticals[j] = CompactVerticalIntegral(cornerA, cornerA + rise, thickness,
                                                                             heightScale, topFeather, raised,
                                                                             sceneGap, tapLength);
                            }
                        }
                        splitVertical = dot(cornerMass, cornerVerticals) / massSum;
                    }
                    vertical = lerp(vertical, splitVertical, splitWeight);
                }
            }
            opticalDensity = density * vertical;
        }
        float sampleDensity = (opticalDensity + upperDensity) * edge * width;
        integral += sampleDensity;
        weightedDepth += sampleDensity * t;
        [branch]
        if (useSun && sampleDensity > 0.0) {
            float stepTransmittance = exp(-sampleDensity * opticalScale);
            float solarWeight = 1.0;
            const float visibility = SolarVisibility(samplePoint, sunSize);
            if (airProfile && upperDensity > 0.0) {
                float upperPhase = airSunPhase;
                [branch]
                if (shaftStrength > 0.0 && visibility > 0.0) {
                    // Trace toward the sun through the opening the provider set in its air profile. The
                    // existing solar shadow map still clips it against the scene geometry.
                    const float canopyHeight = solarStyle.z;
                    const float2 opening = shaftAperture.xy;
                    const float2 radius = shaftAperture.zw;
                    const float2 aperture = (samplePoint.xz + (canopyHeight - samplePoint.y) * canopySlope - opening)
                                            / radius;
                    const float edge = 1.0 - smoothstep(0.06, 1.0, dot(aperture, aperture));
                    const float belowCanopy = 1.0 - smoothstep(canopyHeight - 28.0, canopyHeight, samplePoint.y);
                    upperPhase *= 1.0 + shaftStrength * edge * belowCanopy;
                }
                solarWeight = lerp(1.0, upperPhase, upperDensity / (opticalDensity + upperDensity));
            }
            sunlight += transmittance * (1.0 - stepTransmittance) * visibility * solarWeight;
            transmittance *= stepTransmittance;
        }
    }
    float alpha = 1.0 - exp(-integral * rayLength * cameraForward.w);
    return float4(alpha, weightedDepth / max(integral, 0.00001), zView, last);
}

)hlsl"
R"hlsl(
float4 FogColor(float2 uv, float alpha, float anchor, float sunlight) {
    float3 color = fogColor.rgb;
    float3 ray = 0.0;
    [branch]
    if ((atmosphere.w > 0.0 || lighting.x > 0.0) && alpha > 0.002) ray = WorldRay(uv);
    [branch]
    if (atmosphere.w > 0.0 && alpha > 0.002) {
        float blend = atmosphere.w * smoothstep(540.0, 1120.0, anchor * length(ray));
        color = lerp(color, atmosphere.rgb, blend);
        alpha *= 1.0 - 0.14 * blend * alpha * alpha;
    }
    [branch]
    if (lighting.x > 0.0 && alpha > 0.002) {
        float3 world = cameraEye.xyz + ray * anchor;
        float3 radiance = 0.0;
        float strength = 0.0;
        [loop]
        for (int i = 0; i < int(lighting.x); ++i) {
            float3 distance = world - lights[i].positionRadius.xyz;
            float radius = lights[i].positionRadius.w;
            float fade = saturate(1.0 - dot(distance, distance) / (radius * radius));
            float weight = fade * fade;
            float3 light = lights[i].color.rgb;
            radiance += light * weight;
            strength += max(light.r, max(light.g, light.b)) * weight;
        }
        float3 tint = saturate(0.35 * color + radiance / max(strength, 0.0001));
        color = lerp(color, tint, saturate(0.58 * strength));
    }
    float3 premultiplied = color * alpha;
    if (sunRadiance.w > 0.0) {
        float3 tint = lerp(float3(1.0, 0.86, 0.67), sunRadiance.rgb, 0.45);
        // Include the upper-beam gain in the HDR bound so the boost survives composition.
        const float solarLimit = alpha * (lighting.w > 0.0 ? 4.0 : 1.0) * max(solarStyle.x, 1.0)
                                 * (1.0 + solarStyle.y);
        premultiplied += tint * min(sunlight, solarLimit) * (1.0 - color) * sunRadiance.w;
    }
    return float4(premultiplied, alpha);
}

float4 FullFog(float2 position, float zView) {
    if (cameraEye.w == 2.0) {
        float gray = log2(1.0 + zView) / log2(1.0 + projectionDepth.w);
        return float4(gray, gray, gray, 1.0);
    }
    float2 uv = (position - viewport.xy) / viewport.zw;
    float sunlight;
    float4 fog = March(WorldRay(uv), zView, 0.5, 16, sunlight);
    return FogColor(uv, fog.x, fog.y, sunlight);
}

#if FOG_MSAA
float4 PSMain(float4 position : SV_Position, uint sampleIndex : SV_SampleIndex) : SV_Target {
    return FullFog(SamplePosition(position.xy, sampleIndex),
                   DecodeDepth(worldDepth.Load(int2(position.xy), sampleIndex)));
}
#else
float4 PSMain(float4 position : SV_Position) : SV_Target {
    return FullFog(position.xy, DecodeDepth(NearestDepth(int2(position.xy))));
}
#endif

float HistoryOpacity(int2 pixel, float3 ray, float4 current) {
    float opacity = current.x;
    [branch]
    if (low.z > 0.0 && current.x >= 0.006) {
        float z = current.y;
        float oldEnd = current.w;
        int2 previousPixel = pixel;
        bool valid = true;
        [branch]
        if (previousForward.w > 0.0) {
            float3 relative = cameraEye.xyz + ray * current.y - previousEye.xyz;
            z = dot(relative, previousForward.xyz);
            float2 ndc = float2(dot(relative, previousRight.xyz) / previousRight.w,
                                dot(relative, previousUp.xyz) / previousUp.w) / max(z, 0.0001);
            float2 uv = float2(0.5 + 0.5 * ndc.x, 0.5 - 0.5 * ndc.y);
            valid = z > 0.0 && all(uv >= 0.0) && all(uv < 1.0);
            previousPixel = min(int2(saturate(uv) * low.xy), int2(low.xy) - 1);
            oldEnd = dot(cameraEye.xyz + ray * current.w - previousEye.xyz, previousForward.xyz);
        }
        if (valid) {
            float4 old = reducedFog.Load(int3(previousPixel, 0));
            if (abs(old.y - z) <= max(10.0, 0.065 * z) && old.z >= z &&
                abs(old.w - oldEnd) <= max(12.0, 0.045 * oldEnd) &&
                abs(old.x - current.x) <= max(0.035, 0.13 * current.x)) {
                // Bound the correction relative to thin fog, where a small absolute error is visible as a trail.
                float limit = min(0.035, 0.13 * current.x);
                opacity = lerp(current.x, clamp(old.x, current.x - limit, current.x + limit), low.z);
            }
        }
    }
    return opacity;
}

struct ReducedFogOutput {
    float4 optical : SV_Target0;
    float sunlight : SV_Target1;
};

ReducedFogOutput PSLow(float4 position : SV_Position) {
    float2 uv = position.xy / low.xy;
    float2 footprint = viewport.zw / low.xy;
    // Split full-resolution pixel centers at the low-resolution footprint boundaries.
    // With an odd extent, each axis has one footprint of one pixel and the others of two.
    float2 pixel = floor(position.xy);
    int2 base = int2(ceil(viewport.xy + pixel * footprint - 0.5));
    int2 end = int2(ceil(viewport.xy + (pixel + 1.0) * footprint - 0.5)) - 1;
    float depth = min(min(NearestDepth(base), NearestDepth(int2(end.x, base.y))),
                      min(NearestDepth(int2(base.x, end.y)), NearestDepth(end)));
    float3 ray = WorldRay(uv);
    ReducedFogOutput result;
    result.optical = March(ray, DecodeDepth(depth), low.w, grid.w == 2.0 ? 8 : 12, result.sunlight);
    result.optical.x = HistoryOpacity(int2(position.xy), ray, result.optical);
    return result;
}

#if FOG_MSAA || FOG_LAYER_TUNED
// A/B in one session, no recompile (cbuffer upscaleTuning). Only the MSAA passes read it; the legacy
// passes below keep their bytecode.
static const float kToleranceRelativeUniform = 1.0;  // FogUpscaleTolerance >= 1: uniformity scales with depth
static const float kToleranceSlopeBilateral = 2.0;   // FogUpscaleTolerance >= 2: bilateral allows for the plane's slope
static const float kUniformDepthFraction = 0.01;     // below the upscale tolerance (0.018 z) so uniform pixels stay valid
static const float kUniformDepthFloor = 0.12;
static const float kSlopeReachPixels = 3.0;          // depth change between a pixel and the reduced corners it gathers
static const float kSlopeAllowanceCap = 0.03;        // a real silhouette step still exceeds tolerance plus this
static const float kHeatAlpha = 0.6;

// Depth change per pixel. Derivatives are undefined after a divergent return, so callers take this
// before any early-out (or carry it through the uniform cache).
float DepthSlope(float zView) {
    return max(abs(ddx(zView)), abs(ddy(zView)));
}

float UniformDepthTolerance(float nearView) {
    return upscaleTuning.x >= kToleranceRelativeUniform ? max(kUniformDepthFloor, kUniformDepthFraction * nearView)
                                                          : clamp(0.002 * nearView, 0.12, 1.2);
}

float4 HeatColor(float3 color) {
    return float4(color * kHeatAlpha, kHeatAlpha);
}

#if FOG_LAYER_TUNED && !FOG_MSAA
// The linear layer's diff mode evaluates two tolerance modes in the same pixel and frame.
static float layerToleranceMode = 0.0;
#define FOG_TOLERANCE_MODE layerToleranceMode
#define FOG_HEAT_SKIPS_MARCH (upscaleTuning.y > 0.5 && upscaleTuning.y < 1.5)
#else
#define FOG_TOLERANCE_MODE upscaleTuning.x
#define FOG_HEAT_SKIPS_MARCH (upscaleTuning.y > 0.5)
#endif
// route: 0 = all four reduced corners matched, 1 = bilateral estimate, 2 = exact March fallback
// (with the heatmap on the march is skipped).
float4 UpscaleFog(float2 position, float zView, float slope, out float route) {
#else
float4 UpscaleFog(float2 position, float zView) {
#endif
    float2 uv = (position - viewport.xy) / viewport.zw;
    float tolerance = max(5.0, 0.018 * zView);
#if FOG_MSAA || FOG_LAYER_TUNED
    route = 0.0;
    tolerance += FOG_TOLERANCE_MODE >= kToleranceSlopeBilateral
                     ? min(kSlopeReachPixels * slope, kSlopeAllowanceCap * zView)
                     : 0.0;
#endif
    float4 depths = reducedFog.GatherBlue(fogSampler, uv);
    float4 depthErrors = abs(depths - zView);
    bool useSun = sunRadiance.w > 0.0;
    [branch]
    if (all(depthErrors < tolerance * 0.5)) {
        float4 fog = reducedFog.SampleLevel(fogSampler, uv, 0.0);
        float sunlight = useSun ? reducedSun.SampleLevel(fogSampler, uv, 0.0) : 0.0;
        return FogColor(uv, fog.x, fog.y, sunlight);
    }

    float2 f = frac(uv * low.xy - 0.5);
    float2 inv = 1.0 - f;
    // Gather order is bottom-left, bottom-right, top-right, top-left.
    float4 spatial = float4(inv.x * f.y, f.x * f.y, f.x * inv.y, inv.x * inv.y);
    float4 mismatch = smoothstep(tolerance * 0.5, tolerance, depthErrors);
    float4 compatible = 1.0 - mismatch;
    float3 estimate = 0.0;
    float confidence = 0.0;
    [branch]
    if (any(spatial * compatible > 0.0)) {
        float4 anchors = reducedFog.GatherGreen(fogSampler, uv);
        float4 behind = step(zView + 1.0, depths) * smoothstep(zView, zView + 1.0, anchors);
        compatible *= 1.0 - behind * mismatch;
        float4 weights = spatial * compatible;
        float weightSum = dot(weights, 1.0);
        // One well-matched corner can resolve the pixel, even near the edge of its footprint.
        // The weight cap still fades that corner out as its spatial contribution vanishes.
        float best = max(max(compatible.x, compatible.y), max(compatible.z, compatible.w));
        confidence = min(best, 16.0 * weightSum);
        float solar = useSun ? dot(reducedSun.GatherRed(fogSampler, uv), weights) : 0.0;
        estimate = float3(dot(reducedFog.GatherRed(fogSampler, uv), weights), dot(anchors, weights), solar) /
                   max(weightSum, 0.0001);
#if FOG_MSAA || FOG_LAYER_TUNED
        route = 1.0;
#endif
        [branch]
        if (confidence >= 0.6) return FogColor(uv, estimate.x, estimate.y, estimate.z);
    }
    // Resolve thin foreground features against their actual depth. Fade the reduced estimate out
    // as its footprint becomes unreliable so edges remain continuous during camera motion.
#if FOG_MSAA || FOG_LAYER_TUNED
    route = 2.0;
    [branch]
    if (FOG_HEAT_SKIPS_MARCH) return 0.0;
#endif
    float exactSun;
    float2 exactFog = March(WorldRay(uv), zView, 0.5, 4, exactSun).xy;
    float3 fog = lerp(float3(exactFog, exactSun), estimate, smoothstep(0.0, 0.6, confidence));
    return FogColor(uv, fog.x, fog.y, fog.z);
}

#if FOG_LAYER_TUNED && !FOG_MSAA
float4 UpscaleFog(float2 position, float zView) {
    float route;
    return UpscaleFog(position, zView, 0.0, route);
}
#endif

#if FOG_MSAA
float4 PSUniformFog(float4 position : SV_Position) : SV_Target {
    float2 screen = position.xy + viewport.xy;
    int2 pixel = int2(screen);
    uint width, height, samples;
    worldDepth.GetDimensions(width, height, samples);
    float nearDepth = 1.0, farDepth = 0.0;
    [loop]
    for (uint i = 0; i < samples; ++i) {
        float depth = worldDepth.Load(pixel, i);
        nearDepth = min(nearDepth, depth);
        farDepth = max(farDepth, depth);
    }
    float nearView = DecodeDepth(nearDepth);
    // Before the early-out: a derivative after a divergent return is undefined.
    float slope = DepthSlope(nearView);
    float tolerance = UniformDepthTolerance(nearView);
    // Non-uniform pixels hand their slope to PSUpscaleCached through the unused rgb of the cache.
    if (DecodeDepth(farDepth) - nearView > tolerance)
        return float4(upscaleTuning.x >= kToleranceSlopeBilateral ? min(slope, 60000.0) : 0.0, 0.0, 0.0, -1.0);
    float route;
    float4 fog = UpscaleFog(screen, nearView, slope, route);
    // Heatmap: red = exact March fallback, green = served by the uniform cache.
    return upscaleTuning.y > 0.5 ? HeatColor(route > 1.5 ? float3(1.0, 0.0, 0.0) : float3(0.0, 1.0, 0.0)) : fog;
}

float4 PSUpscaleCached(float4 position : SV_Position, uint sampleIndex : SV_SampleIndex) : SV_Target {
    float4 cached = uniformFog.Load(int3(int2(position.xy - viewport.xy), 0));
    [branch]
    if (cached.a >= 0.0) return cached;
    float route;
    float4 fog = UpscaleFog(SamplePosition(position.xy, sampleIndex),
                            DecodeDepth(worldDepth.Load(int2(position.xy), sampleIndex)), cached.r, route);
    // Heatmap: red = exact March fallback, blue = per-sample bilateral without fallback.
    return upscaleTuning.y > 0.5 ? HeatColor(route > 1.5 ? float3(1.0, 0.0, 0.0) : float3(0.0, 0.0, 1.0)) : fog;
}

float4 PSUpscale(float4 position : SV_Position, uint sampleIndex : SV_SampleIndex) : SV_Target {
    float zView = DecodeDepth(worldDepth.Load(int2(position.xy), sampleIndex));
    float slope = DepthSlope(zView);
    float route;
    float4 fog = UpscaleFog(SamplePosition(position.xy, sampleIndex), zView, slope, route);
    return upscaleTuning.y > 0.5 ? HeatColor(route > 1.5 ? float3(1.0, 0.0, 0.0) : float3(0.0, 0.0, 1.0)) : fog;
}
#else
float4 PSUpscale(float4 position : SV_Position) : SV_Target {
    return UpscaleFog(position.xy, DecodeDepth(NearestDepth(int2(position.xy))));
}
#endif

// A saida legada e premultiplicada em valores codificados sRGB. Converter
// a cor reta antes do blend preserva a energia de volumes sobrepostos.
// Entradas separadas deixam o bytecode dos passes legados inalterado.
#if !FOG_MSAA
float4 LinearFog(float4 fog) {
    if (fog.a <= 0.0) return 0.0;
    float3 color = max(fog.rgb / fog.a, 0.0);
    float3 low = color / 12.92;
    float3 high = pow((color + 0.055) / 1.055, 2.4);
    float3 decoded = float3(color.r <= 0.04045 ? low.r : high.r,
                           color.g <= 0.04045 ? low.g : high.g,
                           color.b <= 0.04045 ? low.b : high.b);
    return float4(decoded * fog.a, fog.a);
}
float4 PSLayer(float4 position : SV_Position) : SV_Target {
    return LinearFog(FullFog(position.xy, DecodeDepth(NearestDepth(int2(position.xy)))));
}
float4 PSLayerUpscale(float4 position : SV_Position) : SV_Target {
    return LinearFog(UpscaleFog(position.xy, DecodeDepth(NearestDepth(int2(position.xy)))));
}
#if FOG_LAYER_TUNED
// Linear-layer upscale with the A/B knobs; compiled apart so PSLayerUpscale keeps its bytecode.
// Heatmap: green = four corners matched, blue = bilateral estimate, red = exact March fallback.
float4 PSLayerUpscaleTuned(float4 position : SV_Position) : SV_Target {
    float zView = DecodeDepth(NearestDepth(int2(position.xy)));
    float slope = DepthSlope(zView);
    float route;
    [branch]
    if (upscaleTuning.y > 1.5) {
        // Diff mode (FogUpscaleHeatmap 2): |tolerance 2 - tolerance 0| x8, opaque, same pixel and frame.
        layerToleranceMode = 0.0;
        float4 reference = LinearFog(UpscaleFog(position.xy, zView, slope, route));
        layerToleranceMode = 2.0;
        float4 candidate = LinearFog(UpscaleFog(position.xy, zView, slope, route));
        return float4(saturate(8.0 * abs(candidate.rgb - reference.rgb)), 1.0);
    }
    layerToleranceMode = upscaleTuning.x;
    float4 fog = UpscaleFog(position.xy, zView, slope, route);
    [branch]
    if (upscaleTuning.y > 0.5)
        return HeatColor(route > 1.5 ? float3(1.0, 0.0, 0.0) : route > 0.5 ? float3(0.0, 0.0, 1.0) : float3(0.0, 1.0, 0.0));
    return LinearFog(fog);
}
#endif
#endif
)hlsl";
} // namespace Fast
