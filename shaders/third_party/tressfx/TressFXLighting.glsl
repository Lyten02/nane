// TressFX 4.1.0, ComputeDiffuseSpecFactors, adapted from
// GPUOpen-Effects/TressFX src/Shaders/TressFXLighting.hlsl.
// Copyright (c) 2019 Advanced Micro Devices, Inc. All rights reserved.
// MIT license. The full notice is in LICENSES/TressFX.txt.
//
// R is shifted toward the root. Internal reflection (TRT) is coloured
// by the shaft and shifted toward the tip. The baked shaft ID varies
// the scale angle; the pixel footprint broadens both lobes.
vec3 tressfxLightFactors(vec3 view, vec3 light, vec3 tangent,
                         float roughness, float id, float variance) {
    float tl = clamp(dot(tangent,light),-1.0,1.0);
    float te = clamp(dot(tangent,view),-1.0,1.0);
    float sl = sqrt(max(0.0,1.0-tl*tl));
    float se = sqrt(max(0.0,1.0-te*te));
    float cone = mix(.047,.12,id);
    vec2 angle = vec2(2.0,-3.0)*cone;
    vec2 shifted = clamp(-tl*cos(angle)-sl*sin(angle),-1.0,1.0);
    vec2 lobe = clamp(shifted*te+sqrt(max(vec2(0.0),1.0-shifted*shifted))*se,0.0,1.0);
    float exponent = 1.0/(.005+.093*roughness*roughness+.48*variance);
    return vec3(sl,pow(lobe,vec2(exponent,exponent*.45)));
}
