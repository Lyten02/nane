// Fractions to trim from the two ends of a segment to put it inside the
// slabs. A nearly parallel ray fades just outside the edge instead of
// switching the whole segment at once. A zero-length segment tests a flake.
vec2 snowTrim(vec3 gapA, vec3 gapB, vec3 travel, vec3 feather) {
    vec3 scale = 1.0 / max(abs(travel), max(feather, vec3(1e-7)));
    vec3 a = gapA * scale, b = gapB * scale;
    return max(vec2(0), max(vec2(a.x,b.x), max(vec2(a.y,b.y), vec2(a.z,b.z))));
}

float snowExposure(vec3 origin, vec3 segment) {
    // Accumulate covered lengths in four sections. Overlapping roofs must
    // not subtract the same air twice, and a box at the far end can only
    // shelter the part of the ray that actually passes underneath it.
    vec4 covered = vec4(0);
    for (int i = 0; i < int(lighting.rainMotion.w); ++i) {
        vec4 x = lighting.rainShelters[3*i], y = lighting.rainShelters[3*i+1], z = lighting.rainShelters[3*i+2];
        mat3 local = transpose(mat3(x.xyz, y.xyz, z.xyz));
        vec3 a = local * origin + vec3(x.w,y.w,z.w);
        vec3 d = local * segment;
        vec3 b = a + d;
        vec3 up = local[1];
        vec3 feather = 0.6 * vec3(length(x.xyz),length(y.xyz),length(z.xyz));
#ifdef NANE_SNOW_PARTICLES
        // A flake can travel through sheltered air but not through a solid
        // wall or lintel. Trim against the box itself before its sky shadow.
        vec2 solid = snowTrim(abs(a)-1.0,abs(b)-1.0,d,feather*.05);
        float overlap = 1.0-solid.x-solid.y;
        if (overlap >= .025) return 0.0;
        covered = max(covered,vec4(smoothstep(0.0,.025,overlap)));
#endif
        vec2 trim;
        if (up.x == 0.0 && up.z == 0.0) {
            // Upright box, including yaw. Its shelter extends down indefinitely.
            vec3 ga = abs(a) - 1.0, gb = abs(b) - 1.0;
            ga.y = sign(up.y)*a.y - 1.0;
            gb.y = sign(up.y)*b.y - 1.0;
            trim = snowTrim(ga,gb,d,feather);
        } else {
            // Tilted box. Clip against its upward faces and the vertical
            // planes through its silhouette edges (cross with world up).
            vec3 face = sign(up);
            trim = snowTrim(face*a-1.0,face*b-1.0,d,feather);
            vec3 u = abs(up);
            vec3 extent = u.yzx + u.zxy;
            vec3 width = u.yzx*feather.zxy + u.zxy*feather.yzx;
            trim = max(trim, snowTrim(abs(cross(a,up))-extent, abs(cross(b,up))-extent,
                                      cross(d,up), width));
        }
        vec4 start = vec4(0,1,2,3);
        vec4 end = start + 1.0;
        covered = max(covered, min(end,4.0*(1.0-trim.y)) - max(start,4.0*trim.x));
    }
    return 1.0 - dot(covered,vec4(0.25));
}
