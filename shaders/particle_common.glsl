layout(push_constant) uniform ParticleEffect {
    vec4 worldX, worldY, worldZ;
    vec4 projection; // focal scales, source radius, sunlight response
    vec4 startColor;
    vec4 endTint;
    vec4 animation; // lifetime, speed or bolt length, radius, time within cycle
    vec4 motion;    // spread, turbulence, end size or segment count, packed style and seed
} fx;

const uint SOFT = 0u, FLAME = 1u, CLOUD = 2u, RIBBON = 3u;
uint particleShape() { return uint(fx.motion.w) & 3u; }
uint emitterSeed() { return uint(fx.motion.w) >> 4u; }
bool singleShot() { return (uint(fx.motion.w) & 8u) != 0u; }
bool additive() { return (uint(fx.motion.w) & 4u) != 0u; }
