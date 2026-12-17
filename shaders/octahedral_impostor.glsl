// Normalized ellipsoid, Y up. The CPU and GPU both associate grid endpoints
// with tile centers. The four corners of the full octahedron meet at -Y.
vec2 octSigns(vec2 v) { return mix(vec2(-1), vec2(1), greaterThanEqual(v,vec2(0))); }
vec2 octProject(vec3 dir, bool hemi) {
    vec2 p = dir.xz / max(1e-8, abs(dir.x)+abs(dir.z)+(hemi ? max(dir.y,0.0) : abs(dir.y)));
    if (hemi) p = vec2(p.x-p.y,p.x+p.y);
    else if (dir.y < 0.0) p = (1.0-abs(p.yx))*octSigns(p);
    return clamp(p*.5+.5,0.0,1.0);
}
vec3 octFrame(vec2 p, bool hemi) {
    if (hemi) p = vec2(p.x+p.y,p.y-p.x)*.5;
    float y = 1.0-abs(p.x)-abs(p.y);
    if (!hemi && y < 0.0) p = (1.0-abs(p.yx))*octSigns(p);
    return normalize(vec3(p.x,hemi ? max(y,0.0) : y,p.y));
}
mat3 octAxes(vec3 d) {
    vec3 x = dot(d.xz,d.xz)>1e-12 ? normalize(vec3(d.z,0,-d.x)) : vec3(1,0,0);
    return mat3(x,-cross(d,x),d);
}

#ifdef OCT_SAMPLE
layout(location=0) in vec2 cardUv;
layout(location=1) in vec3 cardWorld;
layout(location=2) flat in vec4 cardView;
layout(location=3) flat in vec4 depthRay;
layout(location=4) flat in uint cardToken;
layout(location=5) in vec3 barycentrics;
layout(location=6) flat in vec2 cardProjection;
layout(set=1,binding=0) uniform sampler2D albedoMap;
layout(set=1,binding=1) uniform sampler2D normalDepthMap;
#ifndef OCT_DEPTH
layout(set=1,binding=2) uniform sampler2D surfaceMap;
#endif
struct CardSample {
    vec4 color;
    vec4 normalDepth;
    vec4 surface;
    vec3 weights;
};
// x controls the blend from one view to three. y controls parallax.
// The transition bands avoid a second sharp LOD boundary inside the card range.
vec2 cardQuality(uint preset) {
    if (preset==0u) return smoothstep(vec2(24,56),vec2(32,64),vec2(cardProjection.y));
    return vec2(preset>=2u ? 1.0 : 0.0, preset==3u ? 1.0 : 0.0);
}
void accumulateView(inout CardSample s, vec2 cell, float viewWeight, vec3 q, vec3 dir,
                    float n, bool hemi, float edge, float lod, float tile, float parallax) {
    mat3 axes = octAxes(octFrame(cell*(2.0/(n-1.0))-1.0,hemi));
    vec3 local = q*axes;
    vec3 ray = dir*axes;
    float inv = 1.0/max(ray.z,.15);
    vec2 uv = local.xy/2.25+.5;
    if (parallax>0.0) {
        vec2 initial = (cell+clamp(uv,edge,1.0-edge))/n;
        float z = textureLod(normalDepthMap,initial,lod).w*2.0-1.0;
        vec2 correction = ray.xy*((z-local.z)*inv/2.25);
        uv += parallax*clamp(correction,vec2(-3.0/tile),vec2(3.0/tile));
    }
    vec2 at = (cell+clamp(uv,edge,1.0-edge))/n;
    vec4 color = textureLod(albedoMap,at,lod);
    vec4 nd = textureLod(normalDepthMap,at,lod)*2.0-1.0;
    // Depth values along different frame axes cannot be blended directly.
    nd.w = clamp((nd.w-local.z)*inv,-1.0,1.0);
    float weight = viewWeight*color.a;
    if (any(greaterThan(abs(uv-.5),vec2(.5)))) weight=0.0;
    s.color += vec4(color.rgb,1)*weight;
    s.normalDepth += nd*weight;
#ifndef OCT_DEPTH
    s.surface += textureLod(surfaceMap,at,lod)*weight;
#endif
}
CardSample sampleCard(vec2 quality) {
    bool hemi = cardView.w>0.0;
    float n = abs(cardView.w);
    vec3 dir = cardView.xyz;
    vec2 grid = octProject(dir,hemi)*(n-1.0);
    vec2 base = min(floor(grid),vec2(n-2.0));
    vec2 f = grid-base;
    bool lower = f.x>=f.y;
    vec2 mid = lower ? vec2(1,0) : vec2(0,1);
    vec3 weights = vec3(1.0-max(f.x,f.y),abs(f.x-f.y),min(f.x,f.y));
    // Rounding the grid always selects a vertex of the current triangle.
    vec3 nearest = max(f.x,f.y)<.5 ? vec3(1,0,0) :
                   min(f.x,f.y)>=.5 ? vec3(0,0,1) : vec3(0,1,0);
    weights=mix(nearest,weights,quality.x);
    vec3 q = octAxes(dir)*vec3((cardUv-.5)*2.25,0);
    // Keep both sides of a trilinear sample inside the same tile. At four
    // texels per tile BC7 still has one independent block per view.
    float tile = float(textureSize(albedoMap,0).x)/n;
    vec2 dx=dFdx(cardUv)*tile, dy=dFdy(cardUv)*tile;
    float lod=clamp(.5*log2(max(1.0,max(dot(dx,dx),dot(dy,dy))))-.35,0.0,max(0.0,log2(tile)-2.0));
    float edge=min(.5,.5*exp2(ceil(lod))/tile);
    CardSample s = CardSample(vec4(0),vec4(0),vec4(0),weights);
    // Fixed calls keep all three view addresses independent and let the driver
    // overlap their texture reads. A distant pixel only evaluates its nearest view.
    if (quality.x==0.0) {
        accumulateView(s,floor(grid+.5),1.0,q,dir,n,hemi,edge,lod,tile,0.0);
    } else {
        accumulateView(s,base,weights.x,q,dir,n,hemi,edge,lod,tile,quality.y);
        accumulateView(s,base+mid,weights.y,q,dir,n,hemi,edge,lod,tile,quality.y);
        accumulateView(s,base+1.0,weights.z,q,dir,n,hemi,edge,lod,tile,quality.y);
    }
    float scale = 1.0/max(s.color.a,1e-6);
    s.color.rgb *= scale;
    s.normalDepth *= scale;
    s.surface *= scale;
    return s;
}
float cardDepth(float z) {
    // Clip-space z,w deltas are constant across the orthographic card.
    float w = 1.0/gl_FragCoord.w;
    precise float depth = (gl_FragCoord.z*w + depthRay.w*z)/(w+cardProjection.x*z);
    return clamp(depth,0.0,1.0);
}
float cardCoverage(float alpha, uint debugMode) {
    if (debugMode==1u) {
        vec3 d = barycentrics/max(fwidth(barycentrics),vec3(1e-6));
        return min(d.x,min(d.y,d.z))<.85 ? 1.0 : 0.0;
    }
    return alpha;
}
#endif
