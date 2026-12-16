#ifndef NANE_SKY_STARS
#define NANE_SKY_STARS
// The cloud volume's GBA channels are independent, tileable lattice noise.
// Sample the immutable volume in galactic space, never in weather/wind space.
layout(set=LIGHTING_SET, binding=12) uniform sampler3D starNoise;

vec3 milkyWay(vec3 g, float pixel, out float density) {
    density = 0.0;
    float latitude = abs(g.z);
    if (latitude >= 0.42 || lighting.galacticLongitude90Band.w <= 0.0) return vec3(0.0);

    vec3 large = textureLod(starNoise, g*0.19+vec3(0.17,0.29,0.41), 0.0).gba-0.5;
    // Rotate the finer octaves independently to break up the voxel axes
    // without chaining one dependent texture read after another.
    vec3 oblique = g.yzx+g.zxy-g*0.5;
    vec3 mid = textureLod(starNoise, oblique*0.69, 0.0).gba-0.5;
    vec3 fine = textureLod(starNoise, g.zxy*6.77, 0.0).gba-0.5;
    // Subpixel filaments should fade into the unresolved stellar glow.
    vec3 structure = large+0.86*mid+0.77*fine*(1.0-smoothstep(0.0015,0.004,pixel));

    // Broad old star population, bright inner disc and the central bulge.
    float bulge = exp2(-16.0*(1.0-g.x));
    float inner = smoothstep(-0.8,1.0,g.x);
    float b = g.z+0.035*structure.x;
    float broad = exp2(-b*b*36.0);
    float plane = exp2(-b*b*160.0);
    float knots = exp2(2.4*structure.y);
    float halo = (0.28+0.45*inner)*broad+1.35*bulge*exp2(-b*b*24.0);
    float disc = plane*(0.44+inner+1.8*bulge)*knots;

    // An irregular, branching dust lane cuts through the bright disc.
    float rift = g.z-0.035*g.y+0.093*large.x+0.043*mid.z+0.017*fine.y;
    float dust = exp2(-rift*rift*385.0)*smoothstep(-0.48,0.17,structure.z+0.13);
    float veil = exp2(-b*b*67.0)*smoothstep(-0.12,0.42,structure.x-0.35*structure.y);
    float transmission = (1.0-0.96*dust)*(1.0-0.73*veil);
    float fade = 1.0-smoothstep(0.29,0.42,latitude);
    density = fade*transmission*(halo+disc);
    vec3 clouds = mix(vec3(0.48,0.65,1.0),vec3(1.0,0.80,0.60),bulge);
    vec3 lanes = mix(vec3(0.68,0.83,1.0),vec3(1.0,0.82,0.68),0.52*inner+0.46*dust);
    return fade*transmission*(clouds*halo*(0.73+0.27*knots)+lanes*disc)*0.036;
}

vec3 proceduralStars(vec3 g, float pixel, float density, float glare) {
    // Cubic projection avoids the singularity of RA/Dec at either pole.
    vec3 a = abs(g);
    float major = max(max(a.x,a.y),a.z);
    vec3 face = major == a.x ? g.yzx : (major == a.y ? g.zxy : g);
    uint side = (major == a.x ? 0u : (major == a.y ? 2u : 4u)) + uint(face.z < 0.0);
    // Approximate atan(x)/(pi/4) on a face. Nearly equal angular cells
    // avoid excess stars and higher-frequency shimmer at the corners.
    const float scale = 86.0;
    vec2 uv = face.xy/major;
    vec2 grid = (uv*(1.21-0.21*uv*uv)+1.0)*scale;
    uvec2 cell = uvec2(grid);
    uint id = cell.x + 256u*cell.y + 65536u*side;
    uint seed = id*747796405u+2891336453u;
    uint word = ((seed >> ((seed >> 28u)+4u)) ^ seed)*277803737u;
    uint bits = (word >> 22u)^word;
    uint rank = bits & 255u;
    vec2 center = 0.205+vec2((uvec2(bits) >> uvec2(8,16)) & 255u)*(0.59/255.0);
    vec2 delta = fract(grid)-center;
    float r2 = dot(delta,delta);
    if (rank >= 80u || r2 > 0.042) return vec3(0.0);
    // Keep foreground stars stable at moonrise. Fade the more distant
    // population with the band instead of clipping a star on a dust edge.
    float strength = rank < 11u ? 1.0 : 0.46*density/(1.0+density);
    float mag = float(bits >> 24u)/255.0;
    float bright = mag*mag*mag*mag;
    float width = min(0.185,pixel*scale*mix(1.1,1.6,bright));
    float d2 = r2/(width*width+1e-10);
    float profile = (exp2(-d2*1.58) + 0.048*bright*exp2(-d2*0.29))*(1.0-smoothstep(0.022,0.042,r2));
    float temperature = float((seed >> 18u) & 255u)/255.0;
    vec3 color = mix(vec3(1.0,0.70,0.48),vec3(0.56,0.76,1.0),temperature);
    return color*profile*strength*(0.055+1.7*bright*bright)*(1.0-glare*(0.97-0.54*bright));
}

vec3 addNightStars(vec3 sky, vec3 ray) {
    if (lighting.galacticCenterStars.w <= 0.0 && lighting.galacticLongitude90Band.w <= 0.0) return sky;
    float pixel = max(length(dFdx(ray)),length(dFdy(ray)));
    if (ray.y <= 0.0) return sky;
    vec3 g = vec3(dot(ray,lighting.galacticCenterStars.xyz),
                  dot(ray,lighting.galacticLongitude90Band.xyz),
                  dot(ray,lighting.galacticPoleMoonlight.xyz));
    float glare = lighting.galacticPoleMoonlight.w;
    float nearMoon = max(0.0,dot(ray,lighting.moonDirectionRadius.xyz));
    float contrast = 1.0-glare*nearMoon*nearMoon;
    float density;
    vec3 band = milkyWay(g,pixel,density);
    float faint = lighting.galacticLongitude90Band.w*smoothstep(0.0,0.28,ray.y);
    vec3 stars = proceduralStars(g,pixel,density*faint,glare);
    return sky + contrast*(band*faint + stars*lighting.galacticCenterStars.w*smoothstep(0.0,0.16,ray.y));
}
#endif
