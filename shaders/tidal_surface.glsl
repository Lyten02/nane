// Sand follows world elevation. The swash ribbon carries seabed elevation in UV.x.
float tidalHash(vec2 p) {
    vec3 v = fract(vec3(p.xyx) * vec3(.1031,.1030,.0973));
    v += dot(v, v.yzx + 33.33);
    return fract((v.x+v.y)*v.z);
}
float tidalNoise(vec2 p) {
    vec2 i=floor(p), f=fract(p);
    f=f*f*(3.0-2.0*f);
    return mix(mix(tidalHash(i),tidalHash(i+vec2(1,0)),f.x),
               mix(tidalHash(i+vec2(0,1)),tidalHash(i+1.0),f.x),f.y);
}
float wetSand(vec3 p, float level) {
    float tideMark = .065*tidalNoise(p.xz*1.2)+.10*tidalNoise(p.xz*.29);
    return 1.0-smoothstep(.075,.51,p.y-level-tideMark);
}
#ifdef NANE_TRANSPARENT_PASS
float swashCoverage(vec2 p, float bed, float time, float height) {
    float swell = clamp(height*6.0,0.0,1.5);
    float along = tidalNoise(p*.15);
    float phase = .98*time+along*1.55+.48*sin(dot(p,vec2(.04,.13)));
    float crest = (.16*sin(phase)+.095*sin(.47*phase+.83)) * swell;
    float jitter = .075*(tidalNoise(p*1.23)-.5);
    float distanceToFront = crest - bed + jitter;
    float mainCrest = 1.0-smoothstep(.007,.054,abs(distanceToFront));
    float tail = smoothstep(.012,.060,distanceToFront)*(1.0-smoothstep(.069,.23,distanceToFront));
    float offshore = 1.0-smoothstep(.004,.046,abs(distanceToFront-.45));
    float broken = smoothstep(.37,.72,tidalNoise(p*.59+vec2(time*.054,0)));
    vec2 drift = p*vec2(8.7,12.6) + vec2(.23*time,-.17*time);
    float cells = tidalNoise(drift)+.33*tidalNoise(drift*2.7);
    float vein = 1.0-smoothstep(.040,.185,abs(cells-.64));
    float lace = mix(vein,.24,smoothstep(.35,1.4,max(fwidth(drift.x),fwidth(drift.y))));
    float front = mainCrest*(.34+.58*lace)*(.38+.62*broken);
    return clamp((front + broken*lace*(tail*.41 + offshore*.48))*swell,0.0,.84);
}
#endif
