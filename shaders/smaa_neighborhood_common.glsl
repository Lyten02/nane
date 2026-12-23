// Both spatial and temporal SMAA use the dominant crossing selected by SMAA.h.
// Return the signed weight so callers can fetch the unmixed HDR endpoints.
vec2 smaaCrossing(sampler2D blendTexture, vec2 uv, vec4 adjacent)
{
    vec4 weights = textureLod(blendTexture, uv, 0.0);
    weights.g = textureLod(blendTexture, adjacent.zw, 0.0).g;
    weights.a = textureLod(blendTexture, adjacent.xy, 0.0).a;
    vec2 offset = vec2(weights.a > weights.b ? weights.a : -weights.b,
                       weights.g > weights.r ? weights.g : -weights.r);
    if (abs(offset.x) > abs(offset.y)) offset.y = 0.0;
    else offset.x = 0.0;
    return offset;
}
