#ifndef NANE_LIGHTING_COMMON
#define NANE_LIGHTING_COMMON
#ifndef LIGHTING_SET
#define LIGHTING_SET 2
#endif
#ifndef LIGHTING_BINDING
#define LIGHTING_BINDING 0
#endif
layout(set=LIGHTING_SET,binding=LIGHTING_BINDING,std140) uniform Lighting {
    mat4 shadowMatrices[4];
    mat4 cameraView;
    vec4 shadowSplits;
    vec4 shadowTexelDepth;
    vec4 sunDirectionIntensity;
    vec4 sunColor;
    vec4 skyZenith;
    vec4 skyHorizon;
    vec4 volumeOriginCell;
    vec4 options;
    vec4 volumeParameters;
    uvec4 localLightCounts;
    vec4 clusterProjection;
    vec4 clusterViewport;
    uvec4 clusterDimensions;
    vec4 cloudLayer;
    vec4 cloudWindShadow;
    vec4 cloudVariation;
    vec4 cloudStorm;
    vec4 cloudFlash;
    vec4 rain;
    vec4 rainMotion;
    vec4 rainVelocity;
    vec4 rainShelters[24];
    vec4 cloudCache;
    vec4 cloudGradient;
#ifdef NANE_VOXEL_SAMPLING
    vec4 giFocus;
    vec4 skyOccluderInfo;
    vec4 skyOccluderRows[48];
#endif
#ifdef NANE_SNOWFALL
    layout(offset=1872) vec4 snowMotion;
    vec4 snowfall;
#endif
#ifdef NANE_SKY
    layout(offset=1904) vec4 moonDirectionRadius;
    vec4 moonRadianceSunHeight;
    vec4 moonDiscRight;
    vec4 moonDiscUp;
    vec4 galacticCenterStars;
    vec4 galacticLongitude90Band;
    vec4 galacticPoleMoonlight;
#endif
#ifdef NANE_VOXEL_SAMPLING
    layout(offset=2016) vec4 giGrids[5];
#endif
#ifdef NANE_SNOW_PARTICLES
    layout(offset=2096) vec4 snowFlakes;
#endif
    layout(offset=2112) vec4 clusterLog;
} lighting;
// Analytic lower bound of the continuous overcast deck in cloud_density.glsl:
// baseH in [0.30, 0.90], triangular area 2 * 0.30 * 1.50 * 0.5 = 0.45 -> 0.45 * 12 = 5.4.
bool cloudDeckBlocksReceiver(float receiverY, vec3 sun) {
    if (lighting.cloudWindShadow.w <= 0.5 || lighting.cloudLayer.z <= 0.92 ||
        lighting.cloudGradient.w > 0.0 || sun.y <= 0.0) return false;
    float deckBottom = lighting.cloudLayer.x + 0.30 * lighting.cloudLayer.y;
    float deckTop = lighting.cloudLayer.x + 0.90 * lighting.cloudLayer.y;
    if (receiverY > deckBottom || receiverY + 150000.0 * sun.y < deckTop) return false;
    float deckWeight = smoothstep(0.92, 1.0, lighting.cloudLayer.z);
    return (5.4 * lighting.cloudLayer.w * deckWeight) > 6.22 * sun.y;
}
vec3 dynamicSkyBackground(vec3 direction) {
    float elevation=sqrt(clamp(direction.y,0.0,1.0));
    vec3 color=mix(lighting.skyHorizon.rgb,lighting.skyZenith.rgb,elevation);
    color*=mix(0.12,1.0,smoothstep(-0.3,0.02,direction.y));
    return color;
}
vec3 dynamicSkyDome(float normalY) {
    // The diffuse BRDF consumes E / pi. For the sqrt(elevation) sky gradient
    // the cosine-weighted zenith fraction is 4/5 facing up, about 0.61 on a wall.
    float up = clamp(normalY, -1.0, 1.0);
    float zenith = 0.61 + 0.19 * max(up, 0.0);
    vec3 dome = mix(lighting.skyHorizon.rgb, lighting.skyZenith.rgb, zenith);
    float daylight = smoothstep(0.05, 1.0, lighting.sunDirectionIntensity.w);
    // Keep the upper sky at the engine's outdoor exposure. Haze near the
    // horizon supplies a broader fill on upright surfaces in daylight.
    float horizon = 1.0 - max(up, 0.0);
    vec3 sky = dome * ((0.255 + 0.19 * daylight * horizon) * lighting.skyZenith.w);
    return sky;
}
vec3 dynamicSkyHemisphereAmbient(vec3 normal) {
    float up = clamp(normal.y, -1.0, 1.0);
    float daylight = smoothstep(0.05, 1.0, lighting.sunDirectionIntensity.w);
    vec3 sky = dynamicSkyDome(up);
    // A lower hemisphere approximates diffuse ground return in directions
    // that escape the traced volume, and supplies the same open-air light without GI.
    float projectedSun = max(lighting.sunDirectionIntensity.y, 0.0)
                       * lighting.sunDirectionIntensity.w * 0.31830988618;
    vec3 ground = (sky + lighting.sunColor.rgb * projectedSun * daylight * min(lighting.skyZenith.w, 1.0))
                * vec3(0.36, 0.28, 0.20);
    return mix(ground, sky, 0.5 + 0.5 * up);
}
vec3 dynamicSky(vec3 direction) {
    vec3 color=dynamicSkyBackground(direction);
    float alignment=max(dot(direction,lighting.sunDirectionIntensity.xyz),0.0);
    // A slightly exaggerated angular diameter keeps the sun substantial at a
    // normal game FOV. The radial profile adds center-to-limb shading instead
    // of rendering the photosphere as a flat, hard-edged spot.
    const float photosphereRadius=0.036;
    float angularDistance=sqrt(max(2.0*(1.0-alignment),0.0));
    float normalizedRadius=angularDistance/photosphereRadius;
    float disk=1.0-smoothstep(0.92,1.04,normalizedRadius);
    float mu=sqrt(clamp(1.0-normalizedRadius*normalizedRadius,0.0,1.0));
    float centerWeight=pow(mu,0.35);

    vec3 sunColor=max(lighting.sunColor.rgb,vec3(0.0));
    vec3 limbColor=sunColor*vec3(1.0,0.64,0.38);
    vec3 centerColor=mix(sunColor,vec3(1.0),0.7);
    vec3 photosphere=mix(limbColor,centerColor,centerWeight)
        *disk*mix(5.0,12.0,centerWeight);

    // Two falloff scales approximate the bright inner corona and the much
    // softer atmospheric aureole without requiring a full-screen bloom pass.
    float outsideDistance=max(angularDistance-photosphereRadius,0.0);
    float outsideMask=1.0-disk;
    float innerCorona=exp(-outsideDistance/0.024)*outsideMask;
    float outerCorona=exp(-outsideDistance/0.105)*outsideMask;
    float atmosphericGlow=pow(alignment,64.0);
    vec3 corona=sunColor
        *(innerCorona*0.9+outerCorona*0.18+atmosphericGlow*0.04);

    return color+(photosphere+corona)*lighting.sunDirectionIntensity.w;
}
float cascadeSample(sampler2DShadow atlas,vec3 position,vec3 normal,vec3 lightDirection,int cascade) {
    vec4 clip=lighting.shadowMatrices[cascade]*vec4(position,1);
    vec3 p=clip.xyz/clip.w;
    if(p.z<=0.0 || p.z>=1.0 || any(greaterThan(abs(p.xy),vec2(1)))) return 1;
    vec2 offset=vec2(cascade&1,cascade>>1)*0.5;
    vec2 uv=offset+(p.xy*0.5+0.5)*0.5;
    // Keep the comparison filter inside its tile, including cascade boundaries.
    vec2 atlasSize=vec2(textureSize(atlas,0));
    vec2 texel=1.0/atlasSize;
    uv=clamp(uv,offset+texel*2.0,offset+0.5-texel*2.0);
    // Bias is a fraction of this cascade's world texel, not a fixed fraction
    // of its hundreds-of-metres depth interval. The caller supplies geometric normal.
    float bias=lighting.shadowTexelDepth[cascade]
        *(0.15+0.35*(1.0-max(dot(normal,lightDirection),0.0)));
    // Factor the separable [1,2,1] tent into two bilinear fetches per axis.
    // At fractional texel f its four coefficients are [1-f,2-f,1+f,f].
    // Pair adjacent coefficients to retain the footprint with four PCF fetches.
    vec2 texelPosition=uv*atlasSize-0.5;
    vec2 base=floor(texelPosition)+0.5;
    vec2 f=fract(texelPosition);
    vec2 lowWeight=3.0-2.0*f, highWeight=1.0+2.0*f;
    vec2 lowUv=(base-1.0+(2.0-f)/lowWeight)*texel;
    vec2 highUv=(base+1.0+f/highWeight)*texel;
    // Explicit LOD is valid even where a pixel quad straddles a cascade band.
    float depth=p.z-bias;
    float visibility=lowWeight.x*lowWeight.y*textureLod(atlas,vec3(lowUv,depth),0);
    visibility+=highWeight.x*lowWeight.y*textureLod(atlas,vec3(highUv.x,lowUv.y,depth),0);
    visibility+=lowWeight.x*highWeight.y*textureLod(atlas,vec3(lowUv.x,highUv.y,depth),0);
    visibility+=highWeight.x*highWeight.y*textureLod(atlas,vec3(highUv,depth),0);
    return visibility*(1.0/16.0);
}
float cameraDepth(vec3 position) {
    vec4 z = vec4(lighting.cameraView[0].z, lighting.cameraView[1].z, lighting.cameraView[2].z, lighting.cameraView[3].z);
    return -dot(z, vec4(position,1));
}
float cascadedVisibility(sampler2DShadow atlas,vec3 position,vec3 normal,vec3 lightDirection) {
    float depth=cameraDepth(position);
    int cascade=depth<lighting.shadowSplits.x?0:depth<lighting.shadowSplits.y?1:depth<lighting.shadowSplits.z?2:3;
    if(depth>lighting.shadowSplits.w) return 1;
    float value=cascadeSample(atlas,position,normal,lightDirection,cascade);
    if(cascade<3) {
        float blend=smoothstep(lighting.shadowSplits[cascade]*0.9,lighting.shadowSplits[cascade],depth);
        if(blend>0) value=mix(value,cascadeSample(atlas,position,normal,lightDirection,cascade+1),blend);
    }
    return value;
}
#endif
