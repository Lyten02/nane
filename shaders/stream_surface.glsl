// Channel RGBA: bed transmission, turbulent energy, wet footprint and clearance from solids.
// One upper hemisphere per longitudinal station. RGB contains diffuse bank
// reflectance weighted by coverage, and alpha is the visible fraction of sky.
vec4 sampleStreamBanks(vec3 direction, float station) {
    ivec2 size = textureSize(materialBaseColorTexture, 0);
    float rows = max(1.0, floor(float(size.x) * 0.25));
    float count = max(1.0, floor(float(size.y) / rows));
    float probe = clamp(station, 0.0, 1.0) * (count - 1.0);
    float elevation = asin(clamp(direction.y, 0.0, 1.0)) * 0.63661977;
    float row = mix(0.5, rows - 0.5, elevation);
    float u = fract(atan(direction.z, direction.x) * 0.15915494 + 0.5);
    vec2 uv = vec2(u, (floor(probe)*rows + row) / float(size.y));
    vec2 next = vec2(u, (min(floor(probe)+1.0, count-1.0)*rows + row) / float(size.y));
    return mix(textureLod(materialBaseColorTexture, uv, 0.0),
               textureLod(materialBaseColorTexture, next, 0.0), fract(probe));
}

vec4 flowingStream(vec3 p, vec3 surface, vec3 along, vec2 channelUv) {
    vec2 flow = normalize(along.xz + vec2(.00001,0));
    vec2 crossFlow = vec2(-flow.y, flow.x);
    vec4 bed = texture(materialMetallicRoughnessTexture, channelUv);
    // RGB stream maps sample an alpha of one. Authored contact masks damp the last
    // centimetres of water at the bank and in the lee of emergent stones.
    float clearance = bed.a;
    float rough = bed.g * mix(.19, 1.0, clearance);
    float speed = .46+1.25*rough;
    float phase = frame.surfaceSeconds*.31;
    float a=fract(phase), b=fract(phase+.5);
    float blend=abs(2.0*a-1.0);
    vec2 p0=p.xz-flow*(a*speed/.31), p1=p.xz-flow*(b*speed/.31);
    float coarse=mix(tidalNoise(p0*2.9), tidalNoise(p1*2.9), blend);
    float fine=mix(tidalNoise(p0*10.3+vec2(3,-2)),tidalNoise(p1*10.3+vec2(3,-2)),blend);
    float ripples=sin(dot(p.xz,flow)*15.0-frame.surfaceSeconds*speed*7.0+coarse*4.8);
    vec2 slope=flow*(ripples*(.018+.045*rough))+crossFlow*((coarse-.5)*.16+(fine-.5)*.065);
    slope *= mix(.34,1.0,clearance);
    vec3 n=normalize(surface+vec3(slope.x,0,slope.y));
    vec3 view=normalize(frame.cameraPosition.xyz-p), sun=normalize(frame.sunDirectionIntensity.xyz);
    float facing=clamp(dot(n,view),0.0,1.0);
    float fresnel=.024+.95*pow(1.0-facing,5.0);
    float cloudVis=frame.sunDirectionIntensity.w>0.0 ? cloudSunVisibility(p,sun) : 0.0;
    float direct=cloudVis>0.0 ? sunVisibilityAt(p,n,sun)*cloudVis : 0.0;
    vec3 env=sampleEnvironment(n,view,.20+rough*.26);
    vec3 light=frame.sunColorSkyYaw.rgb*frame.sunDirectionIntensity.w*direct;
    bool localBanks = (pushConstants.padding & 2048u) != 0u;
    if (localBanks) {
        vec4 banks=sampleStreamBanks(reflect(-view,n), channelUv.x);
        vec3 diffuseLight=lighting.skyHorizon.rgb*lighting.skyZenith.w*.82 +
                          frame.sunColorSkyYaw.rgb*frame.sunDirectionIntensity.w*.13;
        // A filtered local hemisphere supplies the directional occluders; the water's
        // own shadow affects direct sunlight but cannot shadow its view of the sky.
        env=mix(env, env*banks.a+banks.rgb*diffuseLight, .90);
    }
    float waterOpacity=mix(.035,.13,clearance)+.47*(1.0-bed.r);
    vec3 water=inBaseColor.rgb*(lighting.skyHorizon.rgb*.46+light*.16);
    float flash=pow(max(dot(normalize(sun+view),n),0.0),mix(360.0,95.0,rough));
    vec3 sum=water*waterOpacity*(1.0-fresnel)+env*fresnel*(localBanks ? 1.0 : .26+.74*direct)+light*flash*.39;
    float alpha=waterOpacity+(1.0-waterOpacity)*fresnel;
    if (localBanks) {
        // Project the ripple pattern onto the bottom using water-column depth and
        // the refracted view direction. Fade subpixel caustics and aerated whitewater.
        float depth=-log(max(bed.r,.015)) / 2.7;
        vec3 ray=refract(-view,n,1.0/1.333);
        vec2 bottom=p.xz+ray.xz*depth/max(.21,-ray.y);
        vec2 q=bottom*7.9;
        float t=frame.surfaceSeconds;
        float fold=abs(sin(q.x+.72*sin(q.y-t*.73)+t*.49)+
                       .84*sin(q.y+.67*sin(q.x+t*.48)-t*.63));
        float footprint=max(fwidth(q.x),fwidth(q.y));
        float filaments=1.0-smoothstep(.015,.16+min(footprint,.32),fold);
        float energy=bed.r*(1.0-bed.r)*4.0*(1.0-rough*.72)*(1.0-fresnel);
        sum+=light*vec3(.048,.041,.023)*filaments*energy*(.45+.55*coarse)*(1.0-smoothstep(.26,1.1,footprint));
    }
    // Turbulent patches break into sub-decimetre bubbles and intermittent streaks.
    vec2 current=vec2(dot(p.xz,flow),dot(p.xz,crossFlow));
    vec2 drift=vec2(frame.surfaceSeconds*.41,0);
    float clusters=tidalNoise(current*vec2(2.7,4.1)-drift);
    vec2 foamUv=current*vec2(22.0,30.0)+vec2(1.7*fine,1.8*coarse);
    float grains=mix(tidalNoise(foamUv-vec2(a*13.0,0)),tidalNoise(foamUv-vec2(b*13.0,0)),blend);
    grains=mix(grains,.51,smoothstep(.35,1.3,max(fwidth(foamUv.x),fwidth(foamUv.y))));
    float aeration=smoothstep(.24,.93,rough);
    float foam=aeration*(.065+.57*smoothstep(.30,.78,clusters)*smoothstep(.30,.74,grains));
    vec3 bubbles=min(vec3(2.25), lighting.skyHorizon.rgb*lighting.skyZenith.w*.72+light*.29)*vec3(.82,.86,.77);
    // In thin water a ripple advances and drains over the uneven edge. Turbulent
    // pockets can leave small strings of bubbles just inside the wetted gravel.
    float shallow = 1.0-clearance;
    float pulse = ripples*.55 + (fine-.5)*.9;
    float coverage = clamp(bed.b + pulse*.48*bed.b*(1.0-bed.b)*shallow, 0.0, 1.0);
    float collar = shallow*smoothstep(.42,.80,bed.b)*smoothstep(.24,.78,bed.g);
    float flecks = smoothstep(.56,.83,grains)*smoothstep(.48,.72,clusters);
    foam = clamp(foam + collar*flecks*.14, 0.0, 1.0);
    return vec4(mix(sum,bubbles,foam),mix(alpha,1.0,foam)) * coverage;
}
