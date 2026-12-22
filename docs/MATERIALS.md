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

Choose `standard` for direct and environment lighting, `unlit` for linear base color times the base-color texture, or `subsurface` for scattering. Accepted profiles are `none`, `narrow`, `medium`, `wide`, `foliage` and `skin`. Strength is a finite number from 0 to 1. The defaults are standard shading, no profile, zero strength and IOR 1.5. The dielectric IOR must be finite and at least 1. Keep glTF optical extensions in `extensionsUsed`. OBJ material import uses IOR 1.5. Full subsurface rendering and MSAA are mutually exclusive.

Base-color and emissive maps use sRGB decoding. Normal maps use a linear view with the model tangent basis. Cooked FBX/OBJ geometry preserves the original UVs. Published model manifests retain per-submesh material assignments. See [Emission](MATERIAL_EMISSION.md) for emissive texture factors and exposure.

## Silhouette parallax occlusion mapping

Set a linear `textures.displacement` map and enable **Silhouette Parallax Occlusion Mapping (SPOM)** in the material editor. The red channel runs from the deepest point at 0 to the highest point at 1. A cooked brick material can use these fields.

```json
{
  "textures": { "displacement": "textures/brick_height.nanetexture.json" },
  "spom": { "enabled": true, "displacement_scale": 0.042, "displacement_center": 0.5, "max_steps": 32 }
}
```

`displacement_scale` is the full relief thickness in model units. Heights equal to `displacement_center` lie on the original mesh. The renderer adapts the ray step count to the projected texture footprint. `max_steps` accepts integers from 4 to 64 and defaults to 32. `up_facing_only`, `normal_threshold` and `uv_edge_fade` can limit relief to upward-facing surfaces and taper it at the outer UV bounds. Existing `tessellation` blocks select SPOM automatically and preserve their height scale, midpoint and enable state.

The indexed triangles rasterize a shell. The color and depth passes trace the view ray through that shell. Directional shadow maps trace from the light. Material maps use the hit UVs, and lighting, depth and temporal reprojection use the hit position. Collider geometry stays on the authored mesh.

Use `"alpha_mode":"mask"` with SPOM for a perforated surface. The ray tests the base texture's alpha multiplied by the material's base alpha at candidate hit UVs against `alpha_cutoff`. A cutout can expose a deeper occupied sample along the ray. The displaced depth, directional and point shadow paths use the same mask. Keep the height and coverage charts registered, including their gutters and mip levels. Large texel jumps, very thin features and grazing angles can need more steps. This is useful for shaved hair, frayed cloth and surface wear.

```json
{
  "alpha_mode": "mask",
  "alpha_cutoff": 0.48,
  "textures": {
    "base_color": "groom_roots_base_color.nanetexture.json",
    "displacement": "groom_roots_displacement.nanetexture.json"
  },
  "spom": { "enabled": true, "displacement_scale": 0.0011, "displacement_center": 0.5, "max_steps": 16 }
}
```

Character Studio can also bake [TressFX guides](TRESSFX.md) for secondary motion. A `strand_hair` material with an alpha mask uses full 2D atlas UVs, with a depth-writing core and feathered transparent edges. Legacy unmasked procedural ribbons keep the analytic cylinder profile.

For an open edge, give the face its own submesh with a rectangular UV domain. UVs can tile across that domain. Silhouette clipping uses its outer bounds and a local curvature approximation on smooth surfaces. Irregular atlas islands, overhangs and disconnected layers need modeled geometry for an accurate outline.

## Skin and indoor reflections

Use `pbr.model = "subsurface"`, `pbr.subsurface_profile = "skin"` and positive `pbr.subsurface_strength` for skin. Direct lights and sky reflections share two equally weighted GGX lobes with roughness scales of 0.80 and 1.10. Pore normals shape the reflections. Curvature and the skin profile control the diffuse transition into shadow. The skin BRDF also works with screen-space scattering off. In full mode the red, green and blue diffusion widths are 2.8, 1.1 and 0.55 mm respectively.

To vary the skin's reflectance across the face, set the root material field `"skin_specular_in_metallic_roughness": true` and supply a linear metallic/roughness texture. Its alpha scales the normal-incidence reflectance derived from IOR. Green still controls roughness and blue controls metallic. The texture cooker filters these channels independently through the mip chain. Materials that omit the flag use the reflectance specified by IOR.

With voxel GI active, skin samples sky visibility along the reflected direction. With GI off, the renderer selects up to 16 nearby opaque boxes within 32 m of the camera from model manifests' `occlusion_boxes`. Place the boxes inside solid geometry and leave window and stair openings clear. Adjacent panels of the same model can cover a continuous ceiling. Roughness softens the edges of the reflected opening. A model without boxes contributes no blocker to this calculation.

## Shore and stream materials

Set the root material field `"tidal_surface":"sand"` for sand whose wetness, roughness and surface relief respond to height relative to the ocean. To add a swash strip, use a narrow shore mesh with `"tidal_surface":"swash"` and `"alpha_mode":"blend"`. Store bottom height in meters in each vertex's U coordinate. Place the submerged part of the strip near the ocean surface.

For flowing water, use `"stream_water":true` and `"alpha_mode":"blend"`. Point the surface tangents downstream and model the rapid's profile in the geometry. The linear `metallic_roughness` texture supplies optical transmission by depth (red), turbulence near rocks (green), shoreline coverage (blue) and the transition from a thin film to free flow (alpha). An RGB texture implies an alpha of 1. Bake depth and coverage against the riverbed and wet rocks in the same coordinate system as the water mesh. Flow follows scene time and works independently of an ocean.

Enable `stream_bank_probes` to use a sequence of upper-hemisphere bank reflection probes in `base_color`. Each probe uses the full image width and one quarter of that width in height. U covers the full azimuth from −π to π, from +X toward +Z. V runs from horizon to zenith. Alpha records visible sky fraction. RGB stores coverage-weighted diffuse bank radiance encoded in sRGB. The stream's U coordinate interpolates adjacent probe positions.

## Geometry and detail transitions

Set `--lod-fade off|bayer4|bayer8` for authored model transitions. `--lod-fade-seconds` accepts 0.05–2 seconds, with a default of 0.25 s. The editor and `render.set_lod_fade` expose the same controls. Omitting `seconds` in MCP retains the duration. Set **Detail AA** on a model or node to `coverage` or `off`. A node without an override inherits the model setting. Enable **Renderer → Output Pipeline → Vegetation AA** to smooth edges on marked surfaces when full-screen anti-aliasing and motion blur are off. This optional display filter defaults to off. The editor saves the checkbox with the scene.
