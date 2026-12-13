// Shared procedural GPU grass reconstruction and wind deformation.
// Mirrors src/gpu_grass.hpp so MaterialModel::gpu_grass (3u) works with any
// non-masked, non-tessellated material and feeds the shared foliage PBR path
// (MaterialModel::subsurface = 2u, SubsurfaceProfile::foliage = 4u).

const uint NANE_MATERIAL_MODEL_SUBSURFACE = 2u;
const uint NANE_MATERIAL_MODEL_GPU_GRASS = 3u;
// A fixed geometry family: ordinary pipelines specialize this to false so
// grass register pressure and instructions disappear from their vertex stage.
layout(constant_id = 7) const bool NANE_ENABLE_GPU_GRASS = false;
const uint NANE_SUBSURFACE_PROFILE_FOLIAGE = 4u;

const float NANE_GRASS_UV_V_BIAS = -2.0;
const float NANE_GRASS_PATCH_ROOT_HALF_EXTENT = 0.44;
const float NANE_GRASS_MIN_BLADE_HEIGHT = 0.34;
const float NANE_GRASS_MAX_BLADE_HEIGHT = 0.68;
const float NANE_GRASS_MIN_BLADE_HALF_WIDTH = 0.011;
const float NANE_GRASS_MAX_BLADE_HALF_WIDTH = 0.020;
const float NANE_GRASS_MIN_NATURAL_BEND = 0.06;
const float NANE_GRASS_MAX_NATURAL_BEND = 0.22;
const float NANE_GRASS_MAX_WIND_DISPLACEMENT = 0.34;
const float NANE_GRASS_WIND_PERIOD_SECONDS = 256.0;
const float NANE_GRASS_DEFAULT_SSS_STRENGTH = 0.65;
const float NANE_GRASS_CREST_ROUGHNESS_REDUCTION = 0.32;
const float NANE_GRASS_CREST_DIELECTRIC_F0 = 0.065;

layout(set = 1, binding = 5, std140) uniform GrassWindMaterial
{
    // w = 1: authored grass vector, w = 3: grass wave number along weather
    // heading. w = 2: canopy base, reciprocal height and tip displacement.
    layout(offset = 16) vec4 wave;
    vec4 response;                 // bend, sheen, world direction X/Z
    vec4 impostorCenter;           // model-local center, active
    vec4 impostorRadii;            // bake normalization
} grassWind;

// Appended after water data in the shared frame buffer. Forcing = world
// direction XZ, wind force, and clip space span of a shadow texel.
#define NANE_WIND_FRAME \
    layout(offset = 15312) vec4 windForcing; \
    vec4 previousWindForcing; \
    vec4 windPixelPlane; \
    vec4 previousWindPixelPlane;

struct GrassWaveSample { vec2 offsetXZ; vec2 slopeXZ; float sheen; float legacy; };

// The same function supplies depth, indexed and mesh color, velocity and shadow
// casters. The pixel plane is constant for an orthographic shadow projection.
GrassWaveSample grassWave(vec3 rest, float seconds, vec4 row0, vec4 row1, vec4 row2,
                          vec4 forcing, vec4 pixelPlane)
{
    GrassWaveSample result = GrassWaveSample(vec2(0), vec2(0), 0.0, 0.0);
    bool legacy = grassWind.wave.w == 0.0;
    if ((legacy && (!NANE_ENABLE_GPU_GRASS || seconds <= 0.0)) ||
        seconds == 0.0 || forcing.z == 0.0) return result;
    seconds = abs(seconds);
    bool tree = grassWind.wave.w == 2.0;
    vec3 root = vec3(row0.w, row1.w, row2.w);
    float metres = max(dot(pixelPlane, vec4(root, 1.0)), 1e-6);
    vec3 axisX = vec3(row0.x, row1.x, row2.x);
    vec3 axisZ = vec3(row0.z, row1.z, row2.z);
    float scale = sqrt(max(dot(axisX, axisX), dot(axisZ, axisZ)) + abs(dot(axisX, axisZ)));
    float force = tree ? forcing.z : min(2.0 * forcing.z, 1.0);
    float reach = tree ? grassWind.wave.z :
        (legacy ? NANE_GRASS_MAX_WIND_DISPLACEMENT :
         max(grassWind.response.x, 0.04 * grassWind.response.y) *
            (NANE_ENABLE_GPU_GRASS ? NANE_GRASS_MAX_BLADE_HEIGHT * NANE_GRASS_MAX_BLADE_HEIGHT : 1.0));
    float displacement = reach * scale * force;
    if (displacement <= 0.35 * metres) return result;
    force *= smoothstep(0.35 * metres, 1.35 * metres, displacement);
    if (legacy) {
        result.legacy = force;
        return result;
    }
    vec2 worldDir = grassWind.wave.w == 1.0 ? grassWind.response.zw : forcing.xy;
    vec2 localDir = row0.xz * worldDir.x + row2.xz * worldDir.y;
    localDir *= inversesqrt(max(dot(localDir, localDir), 1e-12));
    float envelope = force * smoothstep(0.0, 0.5, seconds);
    if (tree) {
        float height = clamp((rest.y - grassWind.wave.x) * grassWind.wave.y, 0.0, 1.0);
        if (height == 0.0) return result;
        // Whole multiples of the wrapping 256 s clock. Neighbouring crowns
        // travel with the gust, with a second mode breaking up synchrony.
        float cycle = seconds * (6.28318530718 / NANE_GRASS_WIND_PERIOD_SECONDS);
        float phase = dot(root.xz, worldDir) * 0.17;
        float sway = 0.50 + 0.29 * sin(phase - 47.0 * cycle)
                   + 0.11 * sin(dot(root.xz, vec2(0.41, -0.69)) - 89.0 * cycle);
        // A continuous branch field keeps split vertices and bark/leaf seams
        // attached. Omit it when its own excursion is subpixel.
        if (displacement > 3.5 * metres && grassWind.impostorCenter.w == 0.0) {
            float detail = smoothstep(3.5 * metres, 13.5 * metres, displacement);
            sway += 0.10 * detail * sin(dot(rest, vec3(1.7, 0.93, -1.23)) + phase - 229.0 * cycle);
        }
        vec2 bend = localDir * (reach * envelope * sway);
        result.offsetXZ = bend * height * height;
        result.slopeXZ = bend * (2.0 * height * grassWind.wave.y);
        return result;
    }
    vec4 point = vec4(rest, 1.0);
    vec2 worldXZ = vec2(dot(row0, point), dot(row2, point));
    vec2 wave = grassWind.wave.w == 3.0 ? worldDir * grassWind.wave.x : grassWind.wave.xy;
    float crest = 0.5 + 0.5 * sin(dot(worldXZ, wave) - seconds * grassWind.wave.z);
    float gust = crest * crest * envelope;
    float h = clamp(rest.y, 0.0, 1.0);
    vec2 bend = localDir * (gust * grassWind.response.x);
    result.offsetXZ = bend * h * h;
    result.slopeXZ = rest.y < 1.0 ? bend * (2.0 * h) : vec2(0);
    result.sheen = gust * grassWind.response.y * clamp(h * 3.0, 0.0, 1.0);
    return result;
}

struct GrassVertexResult {
    vec3 localPosition;
    vec3 localNormal;
    vec3 localTangent;
    vec2 surfaceUv;
    float ambientOcclusionScale;
};

uint grassHashU32(uint value)
{
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    value ^= value >> 16u;
    return value;
}

float grassHashUnit(uint seed)
{
    return float(grassHashU32(seed) & 0x00ffffffu) * (1.0 / 16777216.0);
}

GrassVertexResult evaluateProceduralGrassVertex(
    vec2 encodedUv,
    float windSeconds,
    float legacyStrength,
    vec2 worldWindDir,
    vec4 modelRow0,
    vec4 modelRow2,
    vec3 restPosition, vec3 restNormal, vec3 restTangent)
{
    const float twoPi = 6.28318530718;
    const uint packedU = uint(round(max(encodedUv.x, 0.0)));
    const uint bladeIndex = packedU >> 2u;
    const uint cornerCode = min(packedU & 3u, 2u);
    const float side01 = float(cornerCode) * 0.5;
    const float t = clamp(encodedUv.y - NANE_GRASS_UV_V_BIAS, 0.0, 1.0);
    // Cooked vertices already contain the validated reference blade. An authored
    // wave bends it directly, without reconstructing the legacy wind a second time.
    if (legacyStrength == 0.0) {
        return GrassVertexResult(restPosition, restNormal, restTangent,
                                 vec2(side01, 1.0 - t), mix(0.42, 1.0, sqrt(t)));
    }

    const float r2X = float((bladeIndex * 12664745u + 4538167u) & 0x00ffffffu) *
                      (1.0 / 16777216.0);
    const float r2Z = float((bladeIndex * 9560333u + 9142341u) & 0x00ffffffu) *
                      (1.0 / 16777216.0);
    const uint seedBase = bladeIndex * 8u;
    const float jitterX = (grassHashUnit(seedBase + 0u) - 0.5) * 0.06;
    const float jitterZ = (grassHashUnit(seedBase + 7u) - 0.5) * 0.06;
    const vec2 rootXZ = clamp(
        (vec2(r2X, r2Z) * 2.0 - 1.0) * (NANE_GRASS_PATCH_ROOT_HALF_EXTENT - 0.03) +
            vec2(jitterX, jitterZ),
        vec2(-NANE_GRASS_PATCH_ROOT_HALF_EXTENT),
        vec2(NANE_GRASS_PATCH_ROOT_HALF_EXTENT));

    const float yaw = grassHashUnit(seedBase + 1u) * twoPi;
    const vec2 bladeDir = vec2(cos(yaw), sin(yaw));
    const vec2 bladeSide = vec2(-bladeDir.y, bladeDir.x);
    const float height = mix(
        NANE_GRASS_MIN_BLADE_HEIGHT,
        NANE_GRASS_MAX_BLADE_HEIGHT,
        grassHashUnit(seedBase + 2u));
    const float baseHalfWidth = mix(
        NANE_GRASS_MIN_BLADE_HALF_WIDTH,
        NANE_GRASS_MAX_BLADE_HALF_WIDTH,
        grassHashUnit(seedBase + 3u));
    const float naturalBend = mix(
        NANE_GRASS_MIN_NATURAL_BEND,
        NANE_GRASS_MAX_NATURAL_BEND,
        grassHashUnit(seedBase + 4u));
    const float stiffness = mix(0.65, 1.15, grassHashUnit(seedBase + 5u));
    const float flutterPhase = grassHashUnit(seedBase + 6u) * twoPi;

    const float signedSide = side01 * 2.0 - 1.0;
    const float widthProfile = 1.0 - t * t * (0.65 + 0.35 * t);
    const vec2 acrossXZ = bladeSide * (signedSide * baseHalfWidth * widthProfile);

    vec2 windXZ = vec2(0.0);
    if (windSeconds > 0.0) {
        const float envelope = legacyStrength * smoothstep(0.0, 0.5, windSeconds);
        const vec2 worldWindPerp = vec2(-worldWindDir.y, worldWindDir.x);
        const vec4 localAnchor = vec4(rootXZ.x, 0.0, rootXZ.y, 1.0);
        const vec2 worldRootXZ = vec2(
            dot(modelRow0, localAnchor),
            dot(modelRow2, localAnchor));
        const vec2 axisX = vec2(modelRow0.x, modelRow2.x);
        const vec2 axisZ = vec2(modelRow0.z, modelRow2.z);
        const vec2 localWindRaw = vec2(
            dot(worldWindDir, axisX),
            dot(worldWindDir, axisZ));
        const float localWindLen = length(localWindRaw);
        const vec2 localWindDir = localWindLen > 1.0e-4
            ? (localWindRaw / localWindLen)
            : worldWindDir;
        const vec2 localWindPerp = vec2(-localWindDir.y, localWindDir.x);

        const float omega1 = 59.0 * (twoPi / NANE_GRASS_WIND_PERIOD_SECONDS);
        const float omega2 = 97.0 * (twoPi / NANE_GRASS_WIND_PERIOD_SECONDS);
        const float omega3 = 211.0 * (twoPi / NANE_GRASS_WIND_PERIOD_SECONDS);
        const float gustPhase1 =
            dot(worldRootXZ, worldWindDir) * 0.55 - windSeconds * omega1;
        const float gustPhase2 =
            dot(worldRootXZ, worldWindPerp) * 0.85 - windSeconds * omega2;
        const float gust =
            0.52 + 0.30 * sin(gustPhase1) +
            0.18 * sin(gustPhase2 + flutterPhase * 0.5);
        const float flutter = sin(
            windSeconds * omega3 + flutterPhase +
            dot(worldRootXZ, worldWindDir) * 1.7);
        const float alongWind = envelope * stiffness * (0.22 * gust + 0.04 * flutter);
        const float crossWind =
            envelope * stiffness * (0.045 * sin(gustPhase2 + flutterPhase));
        windXZ = localWindDir * alongWind + localWindPerp * crossWind;
        const float windMag = length(windXZ);
        if (windMag > NANE_GRASS_MAX_WIND_DISPLACEMENT) {
            windXZ *= NANE_GRASS_MAX_WIND_DISPLACEMENT / windMag;
        }
    }

    const vec2 bendXZ = bladeDir * naturalBend + windXZ;
    const float bendMagSq = dot(bendXZ, bendXZ);
    const float verticalScale = inversesqrt(1.0 + 0.85 * bendMagSq);
    const float bendFactor = t * t;
    const vec3 spinePos = vec3(
        rootXZ.x + bendXZ.x * bendFactor,
        height * t * verticalScale,
        rootXZ.y + bendXZ.y * bendFactor);
    const vec3 dSpineDt = vec3(
        bendXZ.x * (2.0 * t),
        height * verticalScale,
        bendXZ.y * (2.0 * t));

    const vec3 localTangent = normalize(vec3(bladeSide.x, 0.0, bladeSide.y));
    const vec3 spineDir = normalize(dSpineDt);
    const vec3 faceNormal = normalize(cross(spineDir, localTangent));
    const vec3 curvedNormal =
        normalize(faceNormal + localTangent * (signedSide * 0.28));

    GrassVertexResult result;
    result.localPosition = spinePos + vec3(acrossXZ.x, 0.0, acrossXZ.y);
    result.localNormal = curvedNormal;
    result.localTangent = localTangent;
    result.surfaceUv = vec2(side01, 1.0 - t);
    result.ambientOcclusionScale = mix(0.42, 1.0, sqrt(t));
    return result;
}

vec3 transformModelPoint(vec4 row0, vec4 row1, vec4 row2, vec3 localPosition)
{
    const vec4 homogeneous = vec4(localPosition, 1.0);
    return vec3(
        dot(row0, homogeneous),
        dot(row1, homogeneous),
        dot(row2, homogeneous));
}
