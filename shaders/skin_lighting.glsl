// World distances are in metres. The surface interface and the diffuse tissue
// share incident energy; only the latter participates in spatial diffusion.
struct SkinSurface
{
    vec3 albedo;
    vec3 f0;
    vec2 roughness;
    vec3 transmittedAlbedo;
    vec3 diffuseNormalWeight;
    vec3 angularRadius;
};

SkinSurface makeSkinSurface(vec3 color, vec3 material, float dielectricF0,
                            float strength, float curvature, float nDotV)
{
    SkinSurface skin;
    skin.albedo = color * (1.0 - material.x);
    skin.f0 = mix(vec3(dielectricF0), color, material.x);
    float roughness = clamp(material.y, pbrMinimumRoughness, 1.0);
    skin.roughness = clamp(roughness * vec2(0.80, 1.10),
                           pbrMinimumRoughness, 1.0);
    // Tissue receives light through the rough dielectric interface twice,
    // on entry and exit. The exit factor is shared by all direct lights.
    float interfaceRoughness = 0.5 * (skin.roughness.x + skin.roughness.y);
    skin.transmittedAlbedo = skin.albedo * (1.0 - fresnelSchlickRoughness(nDotV, skin.f0, interfaceRoughness));
    // Longer paths average more of the pore normal field. Specular always
    // sees the detailed surface normal, including at the terminator.
    skin.diffuseNormalWeight = strength * vec3(0.9, 0.65, 0.35);
    // Same RGB tissue widths as the screen-space skin profile. A uniform
    // angular interval has standard deviation radius / sqrt(3).
    skin.angularRadius = clamp(curvature * strength * 1.73205 *
                               vec3(0.0028, 0.0011, 0.00055), 0.0001, 0.7);
    return skin;
}

vec3 skinDiffuseCosine(SkinSurface skin, float surfaceCosine, float meshCosine)
{
    vec3 x = mix(vec3(surfaceCosine), vec3(meshCosine), skin.diffuseNormalWeight);
    vec3 w = skin.angularRadius;
    // Average max(x+t,0) over [-w,w]. The normalization preserves the
    // cosine integral as the terminator spreads onto the neighbouring tissue.
    vec3 edge = clamp(x + w, vec3(0.0), 2.0*w);
    return (edge*edge/(4.0*w) + max(x-w, vec3(0.0))) / (1.0 + w*w/3.0);
}

PbrLightingComponents evaluateSkinDirect(SkinSurface skin, vec3 normal, vec3 meshNormal,
                                         vec3 view, vec3 light, vec3 incident)
{
    if (max(incident.r, max(incident.g, incident.b)) <= 0.0) {
        PbrLightingComponents zero;
        zero.diffuse = vec3(0.0);
        zero.specular = vec3(0.0);
        return zero;
    }
    float nDotL = dot(normal, light);
    float nDotV = max(dot(normal, view), 0.0001);
    vec3 h = view + light;
    h *= inversesqrt(max(dot(h, h), 1e-8));
    vec3 fresnel = fresnelSchlick(max(dot(view, h), 0.0), skin.f0);
    PbrLightingComponents result;
    float interfaceRoughness = 0.5 * (skin.roughness.x + skin.roughness.y);
    vec3 entering = 1.0 - fresnelSchlickRoughness(max(nDotL, 0.0), skin.f0, interfaceRoughness);
    result.diffuse = incident * skin.transmittedAlbedo * entering * pbrInversePi *
        skinDiffuseCosine(skin, nDotL, dot(meshNormal, light));
    result.specular = vec3(0.0);
    if (nDotL > 0.0) {
        float nDotH = max(dot(normal, h), 0.0);
        float narrow = distributionGgx(nDotH, skin.roughness.x) *
            visibilitySmithGgxCorrelated(nDotV, nDotL, skin.roughness.x);
        float broad = distributionGgx(nDotH, skin.roughness.y) *
            visibilitySmithGgxCorrelated(nDotV, nDotL, skin.roughness.y);
        result.specular = incident * nDotL * fresnel * (0.5 * (narrow + broad));
    }
    return result;
}

vec3 skinEnvironmentReflectance(vec3 f0, float nDotV, float roughness)
{
    vec2 dfg = environmentBrdfApprox(nDotV, roughness);
    return clamp(f0 * dfg.x + dfg.y, 0.0, 1.0);
}
