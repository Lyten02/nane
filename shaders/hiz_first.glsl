float firstLevel(ivec2 p) {
    ivec2 end=ivec2(pc.src)-1;
    vec2 inv=1.0/vec2(textureSize(srcDepth,0));
    ivec2 q=p*2;
    if (all(greaterThan(end,ivec2(0)))) {
        vec4 d=textureGather(srcDepth,vec2(q+1)*inv);
        if ((pc.src.x&1u)!=0u)
            d=min(d,textureGather(srcDepth,vec2(q+ivec2(2,1))*inv));
        if ((pc.src.y&1u)!=0u)
            d=min(d,textureGather(srcDepth,vec2(q+ivec2(1,2))*inv));
        if ((pc.src.x&pc.src.y&1u)!=0u)
            d.x=min(d.x,texelFetch(srcDepth,q+2,0).r);
        return min(min(d.x,d.y),min(d.z,d.w));
    }
    float d=1;
    for(int y=0;y<2+int(pc.src.y&1u);++y)
        for(int x=0;x<2+int(pc.src.x&1u);++x)
            d=min(d,texelFetch(srcDepth,min(end,q+ivec2(x,y)),0).r);
    return d;
}
