float sunlightInMedium(vec3 position, float viewDepth)
{
    int cascade = viewDepth < lighting.shadowSplits.x ? 0 : viewDepth < lighting.shadowSplits.y ? 1 :
                  viewDepth < lighting.shadowSplits.z ? 2 : 3;
    vec4 clip = lighting.shadowMatrices[cascade] * vec4(position, 1.0);
    vec3 p = clip.xyz / clip.w;
    if (p.z <= 0.0 || p.z >= 1.0 || any(greaterThan(abs(p.xy), vec2(1.0)))) return 1.0;
    vec2 tile = vec2(cascade & 1, cascade >> 1) * 0.5;
    vec2 inset = 0.5 / vec2(textureSize(sunAtlas, 0));
    vec2 uv = clamp(tile + (p.xy + 1.0) * 0.25, tile + inset, tile + 0.5 - inset);
    return textureLod(sunAtlas, vec3(uv, p.z - 0.15 * lighting.shadowTexelDepth[cascade]), 0.0);
}
