# Geometry LOD and vegetation

Mesh LOD is the default. To switch a running editor, open **Renderer → Geometry LOD** and choose **Cluster LOD (CLOD)**. The editor rebuilds scene geometry and keeps the camera. The selection lasts for the editor session. Set `"cluster_lod": true` in the project manifest to start in CLOD. The renderer makes CLOD available when GPU visibility and its required device features are available.

**CLOD polygon reduction with distance** sets the maximum projected error from 0.1 to 8 pixels. Increasing it lets the renderer draw coarser clusters sooner. Mesh LOD uses its own thresholds. The game exposes the same slider under **Settings → Graphics**. To compare modes from the command line, use `--geometry-lod mesh` or `--geometry-lod cluster --cluster-error 5`.

CLOD builds a per-material hierarchy for eligible static opaque and alpha-masked meshes. GPU selection uses projected error and visibility for the camera and selects shadow geometry for each cascade. Skinned geometry, SPOM materials and transparent geometry retain their existing rendering paths. For cutout foliage, coarse representatives sample the source alpha texture and preserve source UV footprints to retain crown coverage. Empty parts of a leaf card still reveal the background.

## Inspector settings for groups and instances

Select a folder, model, vegetation layer or planting preset. In **Inspector → Level of detail**, enable **Override group LOD** or **Override object LOD**. A branch inherits the nearest enabled set of controls. Clearing an override restores inheritance. Two instances of the same asset can use different settings.

| Control | Effect |
| --- | --- |
| Detail scale | Multiplies projected geometric error before testing mesh and cluster thresholds. Values above 1 retain detail farther away. The renderer quantizes the scale to steps of 1/128. |
| Last mesh LOD | Sets the coarsest level of an authored mesh chain, from LOD 0 through LOD 5. Cluster selection uses its own hierarchy. |
| Impostor scale | Multiplies the renderer switch diameter and the asset scale. Higher values switch sooner. Zero keeps the mesh. Renderer Off and missing bakes still take precedence. |

For procedural vegetation, select a layer or preset in the hierarchy and **Alt-click** in the viewport to restrict picking to that group. Enable **Override picked instance**. The outline and focus shortcut follow that instance. A grass patch or intact stand is one instance. The individual blades or triangles inside the mesh share the setting.

Scenes and prefabs save optional `lod` objects with `detail_scale`, `max_level` and `impostor_scale`. Sparse `placement_lods` entries identify the patch, original candidate and optional split stand member independently of draw order. Density edits can temporarily hide a candidate. Replacing or reordering source patches or changing the random seed can change which plant occupies the slot. Reset stale overrides in the Inspector. For editor automation, `editor.selection.set` accepts a group handle and optional `ray_origin` and `ray_direction` vectors in world space and reports the picked placement.

## Impostors

Choose **Renderer → Impostor type** or **Settings → Graphics → Distant tree impostors** in the game. Mesh LOD and Cluster LOD support **Off**, **Spherical**, **Octahedral**, **Hemi-Octahedral** and **Per model**. The editor saves the selection in the scene. Game overrides last for the session. The global choices force one representation across the scene without erasing individual choices. A missing requested atlas leaves the original mesh visible.

### Per-model selection

Choose **Per model** in Renderer, then select a model or vegetation layer and set **Inspector → Impostor**. The override applies to every instance of that asset in the scene. **Asset default** removes the override. Saving and undoing changes preserves these choices. To set a project-wide default for a model, set its optional top-level `impostor_type` in the `.naneasset.json` to `off`, `spherical`, `octahedral` or `hemi_octahedral`. With no explicit preference the renderer looks for a hemi-octahedral bake first, then an octahedral bake, then a spherical bake.

The scene can mix types by asset path. An example follows.

```json
{
  "impostor_type": "per_model",
  "impostor_quality": "auto",
  "model_impostors": {
    "models/oak/oak.naneasset.json": "spherical",
    "models/house/house.naneasset.json": "hemi_octahedral",
    "models/aircraft/aircraft.naneasset.json": "octahedral",
    "models/sign/sign.naneasset.json": "off"
  }
}
```

### Adaptive card quality

**Renderer → Card quality** controls octahedral and hemi-octahedral sampling. **Auto** uses projected diameter in render pixels for the camera and texels for the light. Below 24 px it samples one view. From 24 to 32 px it smoothly introduces the two other views. Between 32 and 56 px it uses all three views without parallax. From 56 to 64 px it gradually enables parallax. Above 64 px it uses full correction. All three tiers keep depth offset and the material channels. **Impostor debug → Quality tiers** shows cyan for Performance, green for Balanced and orange for Quality. Spherical always uses its single-view shader.

| Fixed preset | Views | Parallax | Atlas samples per shaded pixel |
| --- | ---: | --- | ---: |
| Performance | 1 | Off | 3 |
| Balanced | 3 | Off | 9 |
| Quality | 3 | On | 12 |

The quality setting does not change the mesh switch diameter. It reuses the same three maps. The renderer keeps uploaded variants cached for switching, so baking only the types required by a model limits residency.

Use Hemi-Octahedral for upright scenery. Below-horizon directions project onto the horizon. Use Octahedral for arbitrary viewing directions. Both mappings fill a square grid with Y up. The baker and GLSL use the same normalized ellipsoid, projection width of 2.25 and 64 texels per view. Full-sphere edges include paired directions.

### Baking

Run the following commands with model paths relative to the asset root. Each invocation updates a single variant.

```text
nane_asset_lod_cooker cook-impostor ASSET_ROOT MODEL.naneasset.json
nane_asset_lod_cooker cook-impostor ASSET_ROOT --type octahedral --grid 12 --geometry horizontal_strips --strips 8 MODEL.naneasset.json
nane_asset_lod_cooker cook-impostor ASSET_ROOT --type hemi_octahedral --grid 16 --geometry convex_hull --format rgba8 MODEL.naneasset.json
```

The default is an 8×8 hemi-octahedral grid, six horizontal strips and BC7. The supported grid range is 4–16. Choose 1–16 horizontal bands. Each nonempty band encloses the union of all views, padded by three texels. A strip contributes two triangles. A convex hull uses a fan. Use `--geometry quad` for a two-triangle reference. The cooker prints the estimated GPU payload including mip levels. The editor reports total resident atlas bytes including inactive variants and device allocation padding.

The model retains its original mesh and LOD chain. Its optional `impostors` object contains `version` 1 and one or both of `octahedral` and `hemi_octahedral`. Each variant stores `grid`, `tile_size`, `center`, `half_extents`, `geometry` and three package-relative texture references. Geometry stores a type and normalized clockwise UV points with the origin at the top left. Strips store `strip_count` and use four successive points per band. An optional `diameter_scale` between 0.0625 and 1 delays the handoff for fine detail such as low grass.

| Map | RGB | Alpha |
| --- | --- | --- |
| atlas | sRGB albedo | coverage |
| normal_depth | linear object-space normal | normalized signed view depth encoded in [0,1] |
| surface | occlusion, roughness, metallic | foliage subsurface strength |

BC7 writes `.nanetex` payloads. RGBA8 uses lossless PNG with deferred decoding. Sampling stays inside individual cells through the last mip with at least four texels per tile. Bakes require static opaque or masked input. Convert procedural grass to a static rest pose on an isolated copy before baking.

### Rendering and diagnostics

**Impostor switch diameter** accepts 8–256 pixels and defaults to 48. LOD fading uses complementary Bayer coverage over ±12.5% around the effective threshold. Turning fading off selects a hard switch. The camera, depth pass and shadow views share card reconstruction. Automatic depth prepass skips cards because they write corrected depth during color rendering. Explicit Full mode also reconstructs them in the depth pass when MSAA is disabled. Shadows select casters using the light's resolution. Indexed cards coexist with mesh shaders for eligible source geometry. Wireframe uses per-triangle barycentrics.

Use `--impostor-type off|spherical|octahedral|hemi_octahedral|per_model`, `--impostor-quality auto|performance|balanced|quality` and `--impostor-debug off|wireframe|weights|depth|normals|quality`. The MCP tool `render.set_impostors` accepts `type`, `quality`, `debug` and `diameter_pixels`. Red and blue show the two diagonal endpoints. Green shows the remaining triangle corner. Inspect `impostor_instances`, `impostor_triangles` and `impostor_atlas_bytes` in MCP state.

### Spherical impostors

Existing `spherical_impostor` model data, including color-only bakes, remains supported. The 8×4 bake and 20-triangle shell are available via `--type spherical`. The scene field `spherical_impostors`, CLI flag `--spherical-impostors` and MCP method `render.set_spherical_impostors` remain supported. An explicit `impostor_type` takes precedence over the old boolean.

**Leaf alpha mask** in the Renderer panel and the in-game Graphics settings controls cutouts on masked foliage cards. **Always** uses the material’s alpha mask at every distance and is the default. **Up to distance** makes the cards solid from the selected camera distance onward. The slider starts at 100 m and covers 1–5000 m. **Off** makes the cards solid at every distance. Depth and shadow passes follow the same camera distance. Baked impostors keep their baked silhouette in all three modes. The editor saves the setting with the scene. In-game changes apply to the current session.

## Experimental mesh shaders

Select `--mesh-shaders vegetation`, `terrain` or `on` (both) in the game or editor. Use `--mesh-shaders off` for the indexed baseline. A project can save the same string in its `mesh_shaders` manifest field. Other projects start with indexed geometry. In a project with mesh shaders enabled, the **Mesh shaders** checkbox in **Renderer** switches drawing paths immediately for the current session.

The Vulkan path groups the authored triangles of each material and LOD into meshlets of up to 64 vertices and 96 triangles. The mesh stage also rejects rigid meshlets outside the camera frustum using a conservative sphere. Camera visibility, LOD fades, impostors and shading use the same scene data in both paths. Terrain here means imported landscape tiles with a detail material, including Forest Steppe. The color pass uses mesh shaders on supported devices with GPU visibility and Mesh LOD. Shadow, depth-only, wireframe, skinned and SPOM draws retain their indexed pipelines. The benchmark JSON records the selected device path in `mesh_shaders`, the number of mesh draw calls in `mesh_shader_draws`, and the landscape subset in `mesh_shader_terrain_draws`.

## Depth prepass and foliage

**Performance → Depth prepass** and `--depth-prepass auto` use the scene to choose the pass. The renderer counts instances of alpha-masked foliage sections when it builds the scene. At 1,024 or more it selects a full prepass for solid rendering without MSAA. The count stays stable when the camera turns. MSAA cutouts need per-sample coverage during color rendering. The existing automatic rule for clustered lighting still applies.

Overlapping leaf cards can cover the same pixel many times. The full pass first writes depth with the alpha mask and LOD dither. Depth equality then rejects hidden fragments before costly lighting. The extra geometry pass costs time even where there is little overlap. Compare `--depth-prepass off`, `partial` (terrain and primitives) and `full` on the same view. The runtime MCP tool `render.set_depth_prepass` accepts the same four modes including `auto`.

The benchmark reports `depth_prepass_requested` and `depth_prepass_actual`. The GPU geometry interval **includes** `average_gpu_depth_prepass_ms`. The visible triangle count describes the selected geometry. It does not measure fragment overdraw or sum work across depth, color and shadow passes.

## Wind across LODs

Use **Window → Weather → Wind** to set heading and speed in projects with Weather and Vegetation. A speed of zero returns vegetation to rest. Tagged static vegetation uses one height range for trunk, leaves, all six mesh LODs and the active impostor. The root stays fixed. Taller plants flex less relative to their height. Authored grass materials retain their own wavelength, response and wave speed. World vegetation follows the weather heading. Standalone grass materials retain their authored heading.

Indexed geometry, mesh shaders and cluster cuts use the same displacement function. Each instance estimates maximum projected travel using wind strength, scale, camera depth, projection and render height. Wind evaluation stops at 0.35 render pixels and fades to full strength at 1.35. Nearby branches get an additional ripple above 3.5 pixels of tip travel. Impostors keep the broad sway. Temporal rendering also evaluates the previous position with the previous transform and wind.

Shadow maps use the light's texel size. With cascade caching enabled, wind alone triggers a refresh when estimated travel since the last draw reaches 0.2 texels. Subpixel casters can keep their cached shadows. Changes to light, camera and scene geometry can still invalidate tiles. Use `--shadow-cache full` as a reference when checking a moving shadow edge.

## Inspecting triangles

The editor and game window titles show the current triangle count as `tris`. Press **F4** or enable **Wireframe (F4)** in Scene View to overlay the selected geometry. The overlay shares the visibility and depth of the color draw. Use `--wireframe` to start with it enabled on a device supporting non-solid fill.

### Weather visibility

The camera can use a coarser populated mesh LOD as contrast falls. It keeps the clear-weather LOD history separately. Both CPU and GPU visibility omit eligible static draws only when the entire bounds lie in the opaque part of the atmospheric fog or blowing snow. Large static meshes can use an 8 × 8 footprint of occupied columns built from all LODs. One potentially visible column keeps the whole draw. This requires no mesh edits. Shadows have their own visibility tests.

The **Rejected** line in the editor reports weather separately. MCP exposes the instance count in `editor.get_state.weather_rejected` and `debug.get_state.render.visibility.weather_rejected`. The latter is included in the existing `occlusion_rejected` total. To check a distant group, hold the camera and weather fixed and toggle the group. Compare `tris` once LOD transitions have settled and the frame counters have updated. Repeat in clear weather to check that the group returns.

## Planting presets

A `vegetation_preset` node groups a planting region, deterministic layer patches and reusable stands. The inspector exposes density, the seed, the center and size of the region, mask offsets and elliptical clearings. Stand definitions retain per-tree variation in scale and rotation. Editing or moving a preset updates instances from the stored seeds and takes part in scene undo and redo. A project can increase `scene_draw_capacity` from 100001 to 262144 when it needs extra visible material sections and impostor draw records.
