bool occludedBounds(vec3 center, vec3 extent, mat4 projection, vec4 params, vec2 guard) {
    vec3 paddedExtent=extent+vec3(params.w*2.0);
#ifdef NANE_HIZ_INTERVAL
    // Conservative clip-space intervals enclose all eight corners. A wider
    // footprint can retain extra geometry, but cannot hide a visible leaf.
    vec4 clip = projection * vec4(center,1.0);
    vec4 radius = abs(projection[0])*paddedExtent.x + abs(projection[1])*paddedExtent.y
                + abs(projection[2])*paddedExtent.z;
    vec4 a=clip-radius, b=clip+radius;
    if (!(a.w>1e-5 && a.z>0.0 && b.z<a.w) || any(isnan(clip)) || any(isinf(clip))) return false;
    vec2 low = min(a.xy/a.w,a.xy/b.w)*0.5+0.5;
    vec2 high = max(b.xy/a.w,b.xy/b.w)*0.5+0.5;
    float nearDepth=b.z/a.w;
#else
    vec2 low=vec2(1e30),high=vec2(-1e30);
    float nearDepth=0.0;
    for (uint i=0u;i<8u;++i) {
        vec3 sign=vec3((i&1u)!=0u ? 1.0:-1.0,(i&2u)!=0u ? 1.0:-1.0,(i&4u)!=0u ? 1.0:-1.0);
        vec4 clip=projection*vec4(center+paddedExtent*sign,1.0);
        if (clip.w<=1e-5 || clip.z>=clip.w || clip.z<=0.0 || any(isnan(clip)) || any(isinf(clip))) return false;
        vec3 ndc=clip.xyz/clip.w;
        vec2 point=ndc.xy*0.5+0.5;
        low=min(low,point); high=max(high,point); nearDepth=max(nearDepth,ndc.z);
    }
#endif
    vec2 uvPad=guard+vec2(params.w*0.25);
    low-=uvPad; high+=uvPad;
    if (any(lessThan(low,vec2(0.0))) || any(greaterThanEqual(high,vec2(1.0)))) return false;
    uvec2 mip0Size=max(uvec2(1u),uvec2(params.xy));
    uint maxMip=uint(params.z);
    vec2 span=max((high-low)*vec2(mip0Size),vec2(1e-6));
    uint mip=uint(clamp(ceil(log2(max(span.x,span.y))),0.0,float(maxMip)));
    uvec2 mipSize=max(uvec2(1u),mip0Size>>mip);
    uvec2 first=uvec2(floor(low*vec2(mipSize)));
    uvec2 last=min(uvec2(floor(high*vec2(mipSize))),mipSize-1u);
    while (any(greaterThan(last-first,uvec2(1u))) && mip<maxMip) {
        ++mip;
        mipSize=max(uvec2(1u),mip0Size>>mip);
        first=uvec2(floor(low*vec2(mipSize)));
        last=min(uvec2(floor(high*vec2(mipSize))),mipSize-1u);
    }
    for (uint y=first.y;y<=last.y;++y) {
        for (uint x=first.x;x<=last.x;++x) {
            if (texelFetch(hizPyramid,ivec2(x,y),int(mip)).r<=nearDepth+1e-5) return false;
        }
    }
    return true;
}
