#ifndef NANE_HAIR_LIGHTING_GLSL
#define NANE_HAIR_LIGHTING_GLSL
#include "third_party/tressfx/TressFXLighting.glsl"

// Vendor-agnostic Marschner / Karis (R + TT + TRT) keratin fiber BRDF
// with Zinke/Kajiya multiple-scattering volume diffuse and 3D groom AO.

float hairGaussian(float variance, float angle)
{
    const float safeVar = max(variance, 1.0e-4);
    return exp(-0.5 * (angle * angle) / safeVar) * inversesqrt(2.0 * pbrPi * safeVar);
}

PbrLightingComponents evaluateHairDirectLight(
    vec3 baseColor,
    float roughness,
    float ao,
    vec3 fiberTangent,
    vec3 macroNormal,
    vec3 viewDirection,
    vec3 lightDirection,
    vec3 lightRadiance,
    float visibility,
    float tanVar, float shaftId)
{
    PbrLightingComponents outComp;
    outComp.diffuse = vec3(0.0);
    outComp.specular = vec3(0.0);
    if (visibility <= 0.0)
    {
        return outComp;
    }

    if (shaftId >= 0.0) {
        vec3 f = tressfxLightFactors(viewDirection, lightDirection, fiberTangent,
                                    roughness, shaftId, tanVar);
        float nl = dot(macroNormal,lightDirection);
        float nv = abs(dot(macroNormal,viewDirection));
        float wrap = clamp((nl+.48)/1.48,0.0,1.0);
        float rim = (1.0-nv)*(1.0-nv);
        vec3 radiance = lightRadiance * visibility;
        float mask = ao*mix(.24,1.0,ao);
        // A cylinder can reflect from any azimuth. At the volume scale the
        // inward half is occluded by other shafts. Weight the white cuticle
        // lobe most strongly where both the lamp and eye see the same side.
        float front = smoothstep(-.18,.70,nl);
        float matte = smoothstep(.38,.73,roughness);
        float reflection = (.09+.91*front)*mask*(.69+.31*nv);
        float intensity = (1.0-.78*roughness)*(.59+.77*shaftId)*(1.0-.54*matte);
        float forward = max(0.0,-dot(viewDirection,lightDirection));
        float escape = mask*mask*(1.0-.71*matte);
        vec3 transmission = sqrt(baseColor)*rim*(.006+.057*forward*forward)*f.x*escape;
        outComp.diffuse = radiance * ((baseColor*(.28+.72*f.x)*wrap*pbrInversePi
            * mix(.30,1.0,ao)) + transmission);
        outComp.specular = radiance*reflection*intensity*
            (vec3(.023*f.y) + .097*sqrt(baseColor)*f.z);
        return outComp;
    }
    const float sinThetaI = clamp(dot(fiberTangent, lightDirection), -0.995, 0.995);
    const float sinThetaO = clamp(dot(fiberTangent, viewDirection), -0.995, 0.995);
    const float thetaI = asin(sinThetaI);
    const float thetaO = asin(sinThetaO);
    const float thetaH = 0.5 * (thetaI + thetaO);
    const float thetaD = 0.5 * abs(thetaI - thetaO);
    const float cosThetaD = max(cos(thetaD), 0.10);

    // Azimuthal vectors perpendicular to root-to-tip fiber tangent
    const vec3 lightPerp = lightDirection - fiberTangent * sinThetaI;
    const vec3 viewPerp = viewDirection - fiberTangent * sinThetaO;
    const float perpLenSq = dot(lightPerp, lightPerp) * dot(viewPerp, viewPerp);
    const float cosPhi = (perpLenSq > 1.0e-8)
        ? clamp(dot(lightPerp, viewPerp) * inversesqrt(perpLenSq), -1.0, 1.0)
        : 1.0;

    // Cuticle scale tilt (~ -4.3 deg toward hair root shifts R toward root, TT/TRT toward tip)
    const float alphaR = -0.075;
    const float alphaTT = -0.5 * alphaR;
    const float alphaTRT = -1.5 * alphaR;

    const float betaM = clamp(roughness, 0.16, 0.72);
    const float safeTanVar = clamp(tanVar, 0.0, 0.30);
    const float baseVarR = max(betaM * betaM * 0.65, 0.014);
    const float varR = baseVarR + 0.45 * safeTanVar;
    const float varTT = 0.36 * baseVarR + 0.25 * safeTanVar;
    const float varTRT = 2.45 * varR;

    const float longR = hairGaussian(varR, thetaH - alphaR);
    const float longTT = hairGaussian(varTT, thetaH - alphaTT);
    const float longTRT = hairGaussian(varTRT, thetaH - alphaTRT);

    // Keratin dielectric Fresnel (IOR = 1.55 => F0 ~ 0.0465)
    const float cosHalfPhi = sqrt(max(0.5 * (1.0 + cosPhi), 0.0));
    const float cosScatter = clamp(cosHalfPhi * cosThetaD, 0.0, 1.0);
    const float fresnelR = 0.0465 + (1.0 - 0.0465) * pow(1.0 - cosScatter, 5.0);

    const float azimR = 0.11 * max(cosHalfPhi, 0.08);
    const float azimTT = 0.75 * exp(-2.8 * max(1.0 + cosPhi, 0.0));
    const float azimTRT = 0.24 * (0.45 + 0.55 * exp(-1.6 * max(1.0 - cosPhi, 0.0)));

    // Optical absorption through keratin cortex for TT (1 pass) and TRT (2 passes)
    const vec3 safePigment = clamp(baseColor, vec3(0.015), vec3(0.98));
    const float invCosD = min(1.0 / cosThetaD, 4.0);
    const vec3 absorbOnePass = pow(safePigment, vec3(0.88 * invCosD));
    const vec3 absorbTwoPass = pow(safePigment, vec3(1.65 * invCosD));

    // Self-shadowing attenuation preserves strand volume without harsh black triangle creases
    const float cosThetaI = sqrt(max(1.0 - sinThetaI * sinThetaI, 0.0));
    const float ndl = dot(macroNormal, lightDirection);
    const float wrap = clamp((ndl + 0.25) / 1.25, 0.0, 1.0);
    const float macroDiffuse = wrap * mix(0.24, 1.0, ao);

    // Dual-scattering multi-bounce diffuse cushion + soft Kajiya wrap
    const float diffuseLobe = (0.20 + 0.80 * cosThetaI) * pbrInversePi;
    const vec3 multiScatterAlbedo = mix(safePigment, sqrt(safePigment), 0.22 * (1.0 - ao));

    const float macroR = smoothstep(-0.20, 0.65, ndl) * mix(0.35, 1.0, ao);
    const float weightR = min(fresnelR * longR * azimR * cosThetaI * macroR, 0.30);
    // A backlight can transmit through the thin silhouette, while the bulk of the groom occludes it.
    const float rim = 1.0 - smoothstep(0.0, 0.55, abs(dot(macroNormal, viewDirection)));
    const vec3 weightTT = (1.0 - fresnelR) * (1.0 - fresnelR) * absorbOnePass * longTT * azimTT * cosThetaI * (ao * ao * 0.42) * max(wrap, rim);
    const vec3 weightTRT = (1.0 - fresnelR) * (1.0 - fresnelR) * absorbTwoPass * (0.18 * longTRT * azimTRT * cosThetaI * smoothstep(-0.35, 0.55, ndl));

    outComp.diffuse = (multiScatterAlbedo * diffuseLobe * macroDiffuse + weightTT) * (lightRadiance * visibility);
    outComp.specular = (vec3(weightR) + weightTRT) * (lightRadiance * visibility);
    return outComp;
}

PbrLightingComponents evaluateHairPunctualLight(
    uint lightIndex,
    vec3 baseColor,
    float roughness,
    float ao,
    vec3 fiberTangent,
    vec3 cylinderNormal,
    vec3 viewDirection,
    vec3 worldPosition,
    float tanVar, float shaftId)
{
    PbrLightingComponents zeroComp;
    zeroComp.diffuse = vec3(0.0);
    zeroComp.specular = vec3(0.0);
    const GpuPunctualLight light = localLights[lightIndex];
    if (light.colorIntensity.w <= 0.0)
    {
        return zeroComp;
    }
    const vec3 toLight = light.positionRange.xyz - worldPosition;
    const float distSq = dot(toLight, toLight);
    const float atten = punctualDistanceAttenuation(distSq, light.positionRange.w);
    if (atten <= 0.0)
    {
        return zeroComp;
    }
    const vec3 lDir = distSq > 1.0e-12 ? toLight * inversesqrt(distSq) : cylinderNormal;
    float angular = 1.0;
    if (light.directionType.w > 0.5)
    {
        const float cosine = dot(light.directionType.xyz, -lDir);
        const float cone = clamp(cosine * light.spotScaleOffset.x + light.spotScaleOffset.y, 0.0, 1.0);
        if (cone <= 0.0)
        {
            return zeroComp;
        }
        angular = cone * cone;
    }
    const vec3 rad = light.colorIntensity.rgb * (light.colorIntensity.w * atten * angular * pointAttenuation(light, toLight));
    return evaluateHairDirectLight(
        baseColor, roughness, ao, fiberTangent, cylinderNormal,
        viewDirection, lDir, rad, 1.0, tanVar, shaftId);
}

PbrLightingComponents evaluateHairSurfaceComponents(
    vec3 clampedBaseColor,
    vec3 materialParameters,
    vec3 cylinderNormal,
    vec3 worldTangent,
    vec3 worldPosition,
    float tanVar, float shaftId)
{
    const float roughness = clamp(materialParameters.y, pbrMinimumRoughness, 1.0);
    const float ao = clamp(materialParameters.z, 0.0, 1.0);
    const vec3 viewDirection = normalize(frame.cameraPosition.xyz - worldPosition);
    const vec3 lightDirection = normalize(frame.sunDirectionIntensity.xyz);

    // Ensure tangent T is a finite unit root-to-tip fiber direction
    const float tanLenSq = dot(worldTangent, worldTangent);
    const vec3 fiberTangent = (tanLenSq > 1.0e-8)
        ? worldTangent * inversesqrt(tanLenSq)
        : normalize(abs(cylinderNormal.y) < 0.9
            ? cross(cylinderNormal, vec3(0.0, 1.0, 0.0))
            : cross(cylinderNormal, vec3(1.0, 0.0, 0.0)));

    PbrLightingComponents total;
    total.diffuse = vec3(0.0);
    total.specular = vec3(0.0);

    // Direct sun light
    float sunVis = 1.0;
    if (frame.sunDirectionIntensity.w > 0.0)
    {
        const float cloudVis = cloudSunVisibility(worldPosition, lightDirection);
        if (cloudVis > 0.0)
        {
            sunVis = sunVisibilityAt(worldPosition, cylinderNormal, lightDirection);
            const vec3 sunRadiance = frame.sunColorSkyYaw.rgb * (frame.sunDirectionIntensity.w * cloudVis);
            const PbrLightingComponents sunHair = evaluateHairDirectLight(
                clampedBaseColor, roughness, ao, fiberTangent, cylinderNormal,
                viewDirection, lightDirection, sunRadiance, sunVis, tanVar, shaftId);
            total.diffuse += sunHair.diffuse;
            total.specular += sunHair.specular;
        }
        else
        {
            sunVis = 0.0;
        }
    }

    // Punctual lights (clustered or looped)
    const uint lightCount = min(lighting.localLightCounts.x, 4096u);
    if (lightCount > 0u)
    {
        bool usedCluster = false;
        if (lighting.localLightCounts.y == 2u)
        {
            const uvec2 dimensions = lighting.clusterDimensions.xy;
            const vec2 uv = gl_FragCoord.xy * lighting.clusterViewport.zw;
            const uvec2 tile = min(uvec2(uv * vec2(dimensions)), dimensions - 1u);
            const float depth = cameraDepth(worldPosition);
            const uint slice = punctualDepthSlice(depth);
            const uint cluster = tile.x + dimensions.x * (tile.y + dimensions.y * slice);
            const uint header = cluster * 2u;
            const uint count = clusterData[header];
            if (clusterData[header + 1u] == 0u)
            {
                usedCluster = true;
                const uint clusterCount = dimensions.x * dimensions.y * lighting.clusterDimensions.z;
                const uint first = clusterCount * 2u + cluster * lighting.clusterDimensions.w;
                const uint listCount = min(count, lighting.clusterDimensions.w);
                for (uint entry = 0u; entry < listCount; ++entry)
                {
                    const PbrLightingComponents pHair = evaluateHairPunctualLight(
                        clusterData[first + entry], clampedBaseColor, roughness, ao,
                        fiberTangent, cylinderNormal, viewDirection, worldPosition, tanVar, shaftId);
                    total.diffuse += pHair.diffuse;
                    total.specular += pHair.specular;
                }
            }
        }
        if (!usedCluster)
        {
            for (uint index = 0u; index < lightCount; ++index)
            {
                const PbrLightingComponents pHair = evaluateHairPunctualLight(
                    index, clampedBaseColor, roughness, ao,
                    fiberTangent, cylinderNormal, viewDirection, worldPosition, tanVar, shaftId);
                total.diffuse += pHair.diffuse;
                total.specular += pHair.specular;
            }
        }
    }

    // Sky / IBL fiber ambient and anisotropic grazing sheen
    float skyVisibility;
    vec3 diffuseAmbient = surfaceDiffuseAmbient(worldPosition, cylinderNormal, skyVisibility);

    const vec3 tanBinorm = viewDirection - fiberTangent * dot(viewDirection, fiberTangent);
    const vec3 anisoNormal = (dot(tanBinorm, tanBinorm) > 1.0e-8)
        ? normalize(mix(normalize(tanBinorm), cylinderNormal, 0.35))
        : cylinderNormal;
    const float envRoughness = clamp(roughness * 0.85, 0.14, 0.78);
    const vec3 envSpec = sampleEnvironment(anisoNormal, viewDirection, envRoughness)
        * (frame.skyAmbient.a * skyVisibility);
    // A broad fiber lobe cannot reflect a sharp white rim at grazing angles.
    const float fresEnv = fresnelSchlickRoughness(dot(anisoNormal, viewDirection), vec3(0.0465), envRoughness).x;

    total.diffuse = max(total.diffuse + clampedBaseColor * diffuseAmbient * mix(0.20, 0.90, ao), vec3(0.0));
    const float environmentGloss = shaftId < 0.0 ? .38 : mix(.36,.13,smoothstep(.30,.68,roughness));
    total.specular = max(total.specular + envSpec * fresEnv * mix(0.15, 0.60, ao) * environmentGloss, vec3(0.0));
    return total;
}

#endif
