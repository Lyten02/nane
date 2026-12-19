#ifdef NANE_PROJECT_SURFACE
#include "project_snow_vertex.glsl"
#else
// The shared terrain stream carries signed X/Z normals. Snow uses five Z bits for crushed powder.
void snowMaterial() {
    int packedZ = int(round(inNormalXZ.y * 32767.0));
    float compaction = float(packedZ & 31) / 31.0;
    vec2 n = vec2(inNormalXZ.x, float(packedZ >> 5) / 1023.0);
    outWorldNormal = vec3(n.x, sqrt(max(1.0-dot(n,n), 0.0)), n.y);
    float dune = sin(inPosition.x * 1.17 + inPosition.z * 0.61);
    vec3 powder = vec3(0.80,0.87,0.94) * (0.98 + 0.02*dune);
    outBaseColor = vec4(mix(powder, vec3(0.38,0.53,0.66), compaction), 1);
    outInstanceIndex = 0u;
    outDielectricF0 = 0.018; // air/ice interface, IOR ~1.31
    outMaterialModel = 2u;
    outSubsurfaceProfile = 2u;
    outSubsurfaceStrength = 0.42;
    outMaterialParameters = vec4(0, mix(0.85,0.43,compaction), mix(1.0,0.82,compaction), 0);
}
#endif
