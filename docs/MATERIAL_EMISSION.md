# Material emission and scene exposure

Cooked `.nanematerial.json` files can define independent emitted radiance:

```json
{
  "pbr": {
    "emissive": [24.0, 8.0, 0.5]
  },
  "textures": {
    "emissive": "textures/neon.nanetexture.json"
  }
}
```

The three factors are linear HDR values in `[0, 65504]`, with zero as the
default. Emissive textures use sRGB decoding. Their linear RGB is multiplied by
the factor and added to surface radiance before exposure and tone mapping.
Without a texture, the factor emits a constant color. A failed texture load
disables emission for that material instead of illuminating its whole surface.
Emission is independent of albedo, metalness and roughness. This does not
inject emissive surfaces into voxel GI or implement bloom.

The glTF importer preserves emissive color, maps and
`KHR_materials_emissive_strength`. Existing materials without emission retain
their previous appearance. Material records occupy bounded, append-only aligned
uniform-buffer slots; published records remain immutable until GPU retirement.

## Game-controlled emission

Set `"runtime_emission": true` alongside `pbr.emissive` to multiply that
material's radiance by the active game module's shared emission scale.
The scale defaults to zero until gameplay or a project lighting preview
supplies a value. Materials without this flag keep their authored emission.

Call `GameplayUpdateContext::set_runtime_lights(lights, scale)` from the
game update with a span of `RuntimePointLight` values. The game owns
placement, timing and fades. It can read the live scene clock with
`lighting_hour()`. Each accepted call replaces the previous list and
sets the scale in [0, 1] for both the point lights and all opted-in
materials. An empty list allows surface emission alone. Zero scale and
stopping play remove the runtime lights. Authored scene lights are separate.

Runtime and authored lights share the 4,096 local light slots. Positions and
ranges use metres, RGB uses linear space and intensity uses candela. Use the
clustered backend or automatic selection for large batches.

- Set `source_radius = RuntimePointLight::unshadowed` and `scattering = 0` for
  direct surface lighting without an individual depth cube or fog integration.
  These points can light moving models and do not test intervening geometry.
- The default positive radius requests shadows. Up to 96 such lights can be
  active in the same batch. Each uses six 96 by 96 shadow faces for opaque
  and alpha-tested models, including skinned meshes. Keep this near plane
  at least 0.02 m, clear of the emitter and below half the light range.
  Positive scattering enables a depth-clipped volume when supported.

Both modes can be mixed in any order. Keep the relative order of shadowed
points stable to reuse cached depths. Invalid values or excess counts reject
the entire update without replacing the last accepted batch.

### Edit mode

A trusted project can set `"editor_light_preview": true` alongside
`game_module` in its project manifest. This opts into loading the project's
native module in Edit mode. The editor validates the normal game ABI and
queries the optional export below without creating a gameplay instance.

```cpp
NANE_GAME_MODULE_EXPORT const nane::GameLightingPreview* nane_get_lighting_preview_v1() noexcept {
    static constexpr nane::GameLightingPreview preview{collect_lights, light_scale};
    return &preview;
}
```

Define both callbacks in the project. The editor calls `collect_lights` with
the visible models and a bounded output span when it replaces the scene
snapshot. Write world-space lights, return the number required and never
retain either span. The editor calls `light_scale(double hour)` with the
live clock. Reuse the same placement and scale functions during gameplay.
The preview is unloaded before Play and refreshed on return to Edit. The
lights are transient and do not become scene nodes.

For camera-dependent lights, export `nane_get_lighting_preview_v2` returning
a `const nane::GameLightingPreviewV2*`. The editor prefers v2 and falls back
to v1 when v2 is absent. It calls `create` once, then `sync` with the asset
root, scene and visible models on each new snapshot. Copy any required data
during the call. In Edit mode `frame` receives the live clock, world camera
position, forward vector and snowfall. The supplied light span fits the remaining scene capacity.
Fill it and return its used count.
The scale defaults to 1 and must be in [0, 1]. An invalid batch clears the
preview until the next snapshot. The editor calls `destroy` before DLL unload.

## Scene exposure

Scenes can save the existing exposure settings in an optional `exposure` block:

```json
{
  "exposure": {
    "mode": "fixed",
    "compensation_ev": 4.830075
  },
  "lighting": {
    "sky_intensity": 3.0
  }
}
```

The editor saves exposure changes with the scene. Runtime and editor use the
saved block unless an explicit `--exposure*` argument overrides it. Missing
blocks retain the normal defaults. `lighting.sky_intensity` defaults to `1`,
accepts finite values in `[0, 64]`, and scales sky illumination and reflections
without changing the visible sky. It is available as **Sky light intensity**
in the lighting controls.

For MiamiClub, UE's manual physical camera uses ISO 100, f/4, 1/60 s and +15 EV
compensation. Its exposure multiplier is
`2^15 / (1.2 * 4^2 * 60) = 28.444444`, equivalent to native fixed compensation
`log2(28.444444) = 4.830075 EV`. The source SkyLight intensity is `3`.
The native procedural sky is an approximation of UE's captured sky; this
conversion does not reproduce Lumen, captured indoor reflections or area lights.
