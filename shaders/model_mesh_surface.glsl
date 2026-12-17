// Six interpolated vec4 locations, one flat uvec4 and gl_Position fit 32 KiB
// even when the device allocates mesh vertex outputs in batches of 256.
#ifdef NANE_MESH_STAGE
#define SURFACE_IO out
#define SURFACE_ARRAY []
#else
#define SURFACE_IO in
#define SURFACE_ARRAY
#endif
layout(location = 0) SURFACE_IO vec4 meshNormalU SURFACE_ARRAY;
layout(location = 1) SURFACE_IO vec4 meshTangentV SURFACE_ARRAY;
layout(location = 2) SURFACE_IO vec4 meshBitangent SURFACE_ARRAY;
layout(location = 3) SURFACE_IO vec4 meshWorld SURFACE_ARRAY;
layout(location = 4) SURFACE_IO vec4 meshAux SURFACE_ARRAY;
#if defined(NANE_MESH_TEMPORAL) || defined(NANE_SSS_TEMPORAL)
layout(location = 5) SURFACE_IO vec4 meshClipXY SURFACE_ARRAY;
#endif
layout(location = 6) flat SURFACE_IO uvec4 meshMaterial SURFACE_ARRAY;
#undef SURFACE_IO
#undef SURFACE_ARRAY

#ifdef NANE_MESH_STAGE
void writeMeshSurface(uint lane, uint sourceIndex)
{
    meshNormalU[lane] = vec4(outWorldNormal, outUv.x);
    meshTangentV[lane] = vec4(outWorldTangent, outUv.y);
#ifdef NANE_MESH_TEMPORAL
    meshBitangent[lane] = vec4(outWorldBitangent, outCurrentClip.w);
    meshWorld[lane] = vec4(outWorldPosition, outPreviousClip.w);
    meshClipXY[lane] = vec4(outCurrentClip.xy, outPreviousClip.xy);
#else
    meshBitangent[lane] = vec4(outWorldBitangent, 0.0);
    meshWorld[lane] = vec4(outWorldPosition, 0.0);
#endif
    // Lit spherical shells need their depth ray. Other surfaces use these
    // channels for vertex-dependent wind, strand coverage and roughness.
    meshAux[lane] = grassWind.impostorRadii.w != 0.0 ? outShadowPosition :
                    vec4(outBaseColor.a, outMaterialParameters.yzw);
    // Bits 0..17 hold the visibility source, 18..22 the material model, 23
    // the payload kind and 24..31 the subsurface profile.
    uint material = sourceIndex | (outMaterialModel << 18u) | (outSubsurfaceProfile << 24u);
    if (grassWind.impostorRadii.w != 0.0) material |= 1u << 23u;
    meshMaterial[lane] = uvec4(material, outLodToken, floatBitsToUint(outDielectricF0),
                               floatBitsToUint(outSubsurfaceStrength));
}
#else
#define inWorldNormal meshNormalU.xyz
#define inWorldTangent meshTangentV.xyz
#define inWorldBitangent meshBitangent.xyz
#define inWorldPosition meshWorld.xyz
#define inUv vec2(meshNormalU.w, meshTangentV.w)
#define inShadowPosition meshAux
#ifdef NANE_SSS_TEMPORAL
#define inCurrentClip vec4(meshClipXY.xy, 0.0, meshBitangent.w)
#define inPreviousClip vec4(meshClipXY.zw, 0.0, meshWorld.w)
#endif
#define inLodToken meshMaterial.y
#define inDielectricF0 uintBitsToFloat(meshMaterial.z)
#define inMaterialModel ((meshMaterial.x >> 18u) & 31u)
#define inSubsurfaceProfile (meshMaterial.x >> 24u)
#define inSubsurfaceStrength uintBitsToFloat(meshMaterial.w)
#endif
