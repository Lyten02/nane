// TressFX 4.1.0, GetExpandedTressFXVert and ComputeCoverage, adapted
// from src/Shaders/TressFXStrands.hlsl and TressFXRendering.hlsl.
// Copyright (c) 2019 Advanced Micro Devices, Inc. All rights reserved.
// MIT license. The full notice is in LICENSES/TressFX.txt.
#ifdef NANE_TRESSFX_VERTEX
// Positions for coverage use half-pixel units. viewport.xy is the origin
// of the Vulkan viewport in framebuffer pixels and zw is its signed size.
vec4 tressfxExpand(vec3 position, vec3 tangent, vec3 eye, float radius, float edge,
                   mat4 vp, vec4 viewport, out vec4 projectedEdges) {
    vec3 axis = cross(tangent, eye - position);
    float length2 = dot(axis,axis);
    vec3 right = length2 > 1.e-15 ? axis * inversesqrt(length2) : vec3(1,0,0);
    vec4 center = vp * vec4(position,1);
    vec4 delta = vp * vec4(right * radius,0);
    vec4 a = center - delta, b = center + delta;
    vec2 first = a.xy / max(a.w,1.e-6);
    vec2 last = b.xy / max(b.w,1.e-6);
    projectedEdges = (vec4(first,last)+1.0)*viewport.zwzw + 2.0*viewport.xyxy;
    vec2 extent = (last-first)*viewport.zw;
    vec2 direction = extent * inversesqrt(max(dot(extent,extent),1.e-12));
    vec4 p = center + edge * delta;
    p.xy += edge * direction * (.71 / viewport.zw) * p.w;
    return p;
}
#else
float tressfxCoverage(vec4 edges, vec2 pixel) {
    float a = length(edges.xy - pixel*2.0);
    float b = length(edges.zw - pixel*2.0);
    float width = length(edges.zw-edges.xy);
    float direction = max(a,b) >= width ? -1.0 : 1.0;
    float distance = direction * min(1.0,min(a,b));
    // Integrate the true diameter for strands narrower than a pixel.
    return (.5 + .5*distance) * min(1.0,width);
}
#endif
