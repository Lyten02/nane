// The centre plane of a cooked opaque box is inside its geometry. Each edge,
// seen from the shading point, bounds a half-space on the sphere of directions.
// Filtering those four edges over the specular lobe keeps a window visible at
// grazing angles and avoids a hard rectangle crossing the face as it turns.
vec2 skyEdgeCoverage(vec3 axis, vec3 plane, float coordinate, float height,
                     vec3 reflection, float spread)
{
    vec3 lower = plane * (1.0 + coordinate) + height * axis;
    vec3 upper = plane * (1.0 - coordinate) - height * axis;
    vec2 lengths2 = vec2(dot(lower, lower), dot(upper, upper));
    vec2 angle = vec2(dot(reflection, lower), dot(reflection, upper))
        * inversesqrt(max(lengths2, vec2(1e-16)));
    return smoothstep(vec2(-spread), vec2(spread), angle);
}

float skySpecularVisibility(vec3 position, vec3 reflection, float roughness)
{
    if (voxelGiCompiled && lighting.options.y > 0.5) {
        return sampleVoxelCascades(position, reflection, false).a;
    }
    // The GGX slope scale is perceptual roughness squared. Reflection across
    // a tilted microfacet deflects the incident ray by twice the facet angle.
    float alpha = roughness * roughness;
    float spread = max(0.001, 2.0 * alpha / (1.0 + alpha * alpha));
    float blocked = 0.0;
    uint groupEnds = uint(lighting.skyOccluderInfo.y);
    int first = 0;
    while (groupEnds != 0u) {
        int last = findLSB(groupEnds);
        groupEnds &= groupEnds - 1u;
        // The receiver and all rectangles in this group share one oriented
        // plane. A ray facing away skips every panel in the group at once.
        vec4 z = lighting.skyOccluderRows[3*first+2];
        float side = dot(z, vec4(position, 1.0));
        vec3 plane = side < 0.0 ? z.xyz : -z.xyz;
        float facing = dot(reflection, plane);
        if (facing >= 0.0 || facing*facing < spread*spread*dot(plane, plane)) {
            float covered = 0.0;
            for (int i = first; i <= last; ++i) {
                vec4 x = lighting.skyOccluderRows[3*i];
                vec4 y = lighting.skyOccluderRows[3*i+1];
                vec2 horizontal = skyEdgeCoverage(x.xyz, plane, dot(x, vec4(position, 1.0)),
                                                  abs(side), reflection, spread);
                vec2 vertical = skyEdgeCoverage(y.xyz, plane, dot(y, vec4(position, 1.0)),
                                                abs(side), reflection, spread);
                vec2 inside = max(vec2(horizontal.x + horizontal.y, vertical.x + vertical.y)
                                  - 1.0, vec2(0.0));
                covered += inside.x * inside.y;
                if (covered >= 1.0) return 0.0;
            }
            // Disjoint coplanar panels add. Overlapping projections from
            // different storeys can hide the same sky, so use their maximum.
            blocked = max(blocked, covered);
        }
        first = last + 1;
    }
    return 1.0 - blocked;
}
