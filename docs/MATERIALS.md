# Materials, water surfaces and LOD

## Material factors

A scene node stores its color alongside its `pbr` object. A cooked `.nanematerial.json` stores its color in `pbr.base_color`. This example gives a lit surface a medium subsurface profile.

```json
{
  "color": [0.45, 0.45, 0.45, 1.0],
  "pbr": {
    "metallic": 0.0,
    "roughness": 0.25,
    "ambient_occlusion": 1.0,
    "ior": 1.33,
    "model": "subsurface",
    "subsurface_profile": "medium",
    "subsurface_strength": 0.75
  }
}
```

Choose `standard` for direct and environment lighting, `unlit` for linear base color times the base-color texture, or `subsurface` for scattering. Accepted profiles are `none`, `narrow`, `medium` and `wide`. Strength is a finite number from 0 to 1. The defaults are standard shading, no profile, zero strength and IOR 1.5. The dielectric IOR must be finite and at least 1. Keep glTF optical extensions in `extensionsUsed`. OBJ material import uses IOR 1.5. Full subsurface rendering and MSAA are mutually exclusive.

Base-color and emissive maps use sRGB decoding. Normal maps use a linear view with the model tangent basis. Cooked FBX/OBJ geometry preserves the original UVs. Published model manifests retain per-submesh material assignments. See [Emission](MATERIAL_EMISSION.md) for emissive texture factors and exposure.

## Shore and stream materials

Set the root material field `"tidal_surface":"sand"` for sand whose wetness, roughness and surface relief respond to height relative to the ocean. To add a swash strip, use a narrow shore mesh with `"tidal_surface":"swash"` and `"alpha_mode":"blend"`. Store bottom height in meters in each vertex's U coordinate. Place the submerged part of the strip near the ocean surface.

For flowing water, use `"stream_water":true` and `"alpha_mode":"blend"`. Point the surface tangents downstream and model the rapid's profile in the geometry. The linear `metallic_roughness` texture supplies optical transmission by depth (red), turbulence near rocks (green), shoreline coverage (blue) and the transition from a thin film to free flow (alpha). An RGB texture implies an alpha of 1. Bake depth and coverage against the riverbed and wet rocks in the same coordinate system as the water mesh. Flow follows scene time and works independently of an ocean.

Enable `stream_bank_probes` to use a sequence of upper-hemisphere bank reflection probes in `base_color`. Each probe uses the full image width and one quarter of that width in height. U covers the full azimuth from −π to π, from +X toward +Z. V runs from horizon to zenith. Alpha records visible sky fraction. RGB stores coverage-weighted diffuse bank radiance encoded in sRGB. The stream's U coordinate interpolates adjacent probe positions.

## Geometry and detail transitions

Set `--lod-fade off|bayer4|bayer8` for authored model transitions. `--lod-fade-seconds` accepts 0.05–2 seconds, with a default of 0.25 s. The editor and `render.set_lod_fade` expose the same controls. Omitting `seconds` in MCP retains the duration. Set **Detail AA** on a model or node to `coverage` or `off`. A node without an override inherits the model setting. Detail coverage can smooth marked surfaces even when full-screen anti-aliasing is off.
