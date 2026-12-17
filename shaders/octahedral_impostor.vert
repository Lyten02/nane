#version 450
#extension GL_GOOGLE_include_directive : require
#include "visibility_layout.glsl"
#include "lod_fade.glsl"
#include "lod_scale.glsl"
#include "grass_vertex.glsl"
#include "spherical_impostor.glsl"
#include "octahedral_impostor.glsl"
#include "model_instance_data.glsl"
#include "pbr_material.glsl"

#ifndef OCT_POINT
layout(set=0,binding=0,std140) uniform Frame {
    mat4 viewProjection;
    mat4 inverseViewProjection;
    vec4 globalRotation;
    vec4 cameraPosition;
    vec4 sunDirectionIntensity;
    vec4 sunColorSkyYaw;
    vec4 skyAmbient;
    mat4 lightViewProjection;
    vec4 shadowMapParameters;
    mat4 unjitteredViewProjection;
    mat4 previousUnjitteredViewProjection;
    NANE_WIND_FRAME
} frame;
layout(set=0,binding=5,std430) readonly buffer Visibility {
    uint counters[kVisibilityCounters];
    uint visibleIndices[];
};
#ifdef OCT_SHADOW
layout(push_constant) uniform ShadowPush { layout(offset=16) mat4 light; } shadow;
#endif
#else
layout(push_constant) uniform PointPush {
    layout(offset=16) mat4 mvp;
    vec4 localToLight;
} point;
#endif
layout(location=0) in vec3 bary;
layout(location=2) in vec2 uv;
layout(location=0) out vec2 cardUv;
layout(location=1) out vec3 cardWorld;
layout(location=2) flat out vec4 cardView;
layout(location=3) flat out vec4 depthRay;
layout(location=4) flat out uint cardToken;
layout(location=5) out vec3 barycentrics;
layout(location=6) flat out vec2 cardProjection; // clip W delta, projected diameter in pixels
#ifndef OCT_DEPTH
layout(location=7) flat out mat3 normalMatrix;
layout(location=10) flat out vec4 tint;
layout(location=11) flat out vec2 material;
#ifdef NANE_SSS_TEMPORAL
layout(location=12) out vec4 currentClip;
layout(location=13) out vec4 previousClip;
layout(location=14) flat out vec4 currentRay;
layout(location=15) flat out vec4 previousRay;
#endif
#endif
invariant gl_Position;
#ifdef NANE_SELECTION
#include "selection_vertex.glsl"
#endif
void main() {
#ifdef OCT_POINT
    vec3 radius=grassWind.impostorRadii.xyz;
    vec3 ray=point.localToLight.xyz/radius;
    vec3 dir=dot(ray,ray)>1e-20 ? normalize(ray) : vec3(0,0,1);
    vec3 rest=grassWind.impostorCenter.xyz+radius*(octAxes(dir)*vec3((uv-.5)*2.25,0));
    vec4 clipRay=point.mvp*vec4(radius*dir,0);
    cardWorld=rest;
    cardUv=uv;
    barycentrics=bary;
    cardView=vec4(dir,grassWind.impostorCenter.w);
    cardToken=0u;
    depthRay=vec4(0,0,0,clipRay.z);
    cardProjection=vec2(clipRay.w,point.localToLight.w);
    gl_Position=point.mvp*vec4(rest,1);
#else
#ifdef OCT_SHADOW
    uint index = frame.globalRotation.y>.5 ? visibleIndices[gl_InstanceIndex] : gl_InstanceIndex;
    mat4 projection = shadow.light;
#else
    uint token = frame.globalRotation.x>.5 ? visibleIndices[gl_InstanceIndex] : gl_InstanceIndex;
    uint index = lodSource(token);
    mat4 projection = frame.viewProjection;
#endif
#ifdef NANE_SELECTION
    if (!selectedInstance(index)) return;
#endif
    EditorInstanceData instance = instances[index];
    vec4 a=instance.modelRow0,b=instance.modelRow1,c=instance.modelRow2;
    mat3 m = transpose(mat3(a.xyz,b.xyz,c.xyz));
    vec3 center = grassWind.impostorCenter.xyz, radius = grassWind.impostorRadii.xyz;
    vec3 anchor = m*center+vec3(a.w,b.w,c.w);
#ifdef OCT_SHADOW
    vec3 toEye=frame.sunDirectionIntensity.xyz;
    vec3 lightRow=vec3(projection[0].x,projection[1].x,projection[2].x);
    vec4 plane=vec4(0,0,0,frame.windForcing.w*inversesqrt(max(dot(lightRow,lightRow),1e-12)));
    cardToken=0u;
#else
    vec3 toEye=frame.cameraPosition.xyz-anchor;
    vec4 plane=frame.windPixelPlane;
    cardToken=modelCoverageToken(token,instance.materialParameters.w);
#endif
    mat3 normal=mat3(cross(m[1],m[2]),cross(m[2],m[0]),cross(m[0],m[1]));
    normal *= dot(m[0],normal[0])<0.0 ? -1.0 : 1.0;
    vec3 ray=(toEye*normal)/radius;
    vec3 dir=dot(ray,ray)>1e-20 ? normalize(ray) : vec3(0,0,1);
    vec3 rest=center+radius*(octAxes(dir)*vec3((uv-.5)*2.25,0));
    vec3 local=rest;
    local.xz+=grassWave(rest,frame.globalRotation.z,a,b,c,frame.windForcing,plane).offsetXZ;
    cardWorld=m*local+vec3(a.w,b.w,c.w);
    cardUv=uv;
    barycentrics=bary;
    cardView=vec4(dir,grassWind.impostorCenter.w);
    vec3 worldRay=m*(radius*dir);
    vec4 clipRay=projection*vec4(worldRay,0);
    depthRay=vec4(worldRay,clipRay.z);
    // The plane is in world units per pixel. Its xyz length is 1/focal for
    // perspective and zero for orthographic shadow views. Match LOD near depth.
    float r=max(max(radius.x,radius.y),radius.z)*lodTransformScale(a.xyz,b.xyz,c.xyz);
    float pixel=dot(plane,vec4(anchor,1))-r*length(plane.xyz);
    cardProjection=vec2(clipRay.w,2.0*r/max(pixel,1e-8));
    gl_Position=projection*vec4(cardWorld,1);
#ifndef OCT_DEPTH
    normalMatrix=normal;
    tint=instance.baseColor;
    material=vec2(materialDielectricF0(instance.indexOfRefraction),instance.subsurfaceStrength);
#ifdef NANE_SSS_TEMPORAL
    vec4 pa=instance.previousRow0,pb=instance.previousRow1,pc=instance.previousRow2;
    mat3 prev=transpose(mat3(pa.xyz,pb.xyz,pc.xyz));
    vec3 prevLocal=rest;
    prevLocal.xz+=grassWave(rest,frame.globalRotation.w,pa,pb,pc,frame.previousWindForcing,frame.previousWindPixelPlane).offsetXZ;
    currentClip=frame.unjitteredViewProjection*vec4(cardWorld,1);
    previousClip=frame.previousUnjitteredViewProjection*vec4(prev*prevLocal+vec3(pa.w,pb.w,pc.w),1);
    currentRay=frame.unjitteredViewProjection*vec4(worldRay,0);
    previousRay=frame.previousUnjitteredViewProjection*vec4(prev*(radius*dir),0);
#endif
#endif
#endif
}
