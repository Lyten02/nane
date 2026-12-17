// Material draws of one tree have different compacted source indices. Seed the
// coverage mask with their common scene instance so the two representations complement.
uint modelCoverageToken(uint token, float instanceId) {
    return (token & 0x80000000u) == 0u ? token : (token & ~0x3ffffu) | (uint(instanceId) & 0x3ffffu);
}

// Spherical single-frame sampling.
// Same orthographic atlas convention as the cooker. All vertices in an instance choose
// one view from its center. Only UVs change as the camera orbits the stationary shell.
vec2 sphericalImpostorUv(vec3 position, vec3 eye, vec4 r0, vec4 r1, vec4 r2, out vec4 depthRay) {
    vec3 center = grassWind.impostorCenter.xyz;
    vec3 radii = grassWind.impostorRadii.xyz;
    vec4 p = vec4(center, 1.0);
    vec3 delta = eye - vec3(dot(r0,p), dot(r1,p), dot(r2,p));
    mat3 model = transpose(mat3(r0.xyz, r1.xyz, r2.xyz));
    vec3 co0 = cross(model[1], model[2]);
    vec3 co1 = cross(model[2], model[0]);
    vec3 co2 = cross(model[0], model[1]);
    vec3 ray = vec3(dot(co0,delta), dot(co1,delta), dot(co2,delta)) / radii;
    ray *= sign(dot(model[0], co0));
    vec3 dir = dot(ray,ray) > 1e-20 ? normalize(ray) : vec3(0,0,1);
    vec2 xz = dir.xz;
    float azimuth = dot(xz,xz) > 1e-10 ? atan(xz.x,xz.y) : 0.0;
    float column = mod(floor(azimuth * (4.0 / 3.14159265) + 0.5), 8.0);
    // Elevations are -60, 0, 45 and 90 degrees; use midpoints between the baked views.
    float row = float(dir.y >= -0.5) + float(dir.y >= 0.38268343) + float(dir.y >= 0.92387953);
    vec3 right = vec3(cos(azimuth), 0, -sin(azimuth));
    vec3 up = cross(dir, right);
    vec3 q = (position - center) / radii;
    // A unit of baked depth is measured in normalised ellipsoid space.
    depthRay = vec4(model * (radii * dir), dot(q,dir));
    vec2 uv = vec2(dot(q,right), -dot(q,up)) / 2.6 + 0.5;
    return (vec2(column, row) + uv) / vec2(8, 4);
}
