# Geometry LOD and vegetation

Mesh LOD is the default. To switch a running editor, open **Renderer → Geometry LOD** and choose **Cluster LOD (CLOD)**. The editor rebuilds scene geometry and keeps the camera. The selection lasts for the editor session. Set `"cluster_lod": true` in the project manifest to start in CLOD. The renderer makes CLOD available when GPU visibility and its required device features are available.

**CLOD polygon reduction with distance** sets the maximum projected error from 0.1 to 8 pixels. Increasing it lets the renderer draw coarser clusters sooner. Mesh LOD uses its own thresholds. The game exposes the same slider under **Settings → Graphics**. To compare modes from the command line, use `--geometry-lod mesh` or `--geometry-lod cluster --cluster-error 5`.

CLOD builds a per-material hierarchy for eligible static opaque and alpha-masked meshes. GPU selection uses projected error and visibility for the camera and selects shadow geometry for each cascade. Skinned geometry, SPOM materials and transparent geometry retain their existing rendering paths. For cutout foliage, coarse representatives sample the source alpha texture and preserve source UV footprints to retain crown coverage. Empty parts of a leaf card still reveal the background.

## Spherical tree impostors

Bake an asset with `nane_asset_lod_cooker cook-impostor ASSET_ROOT MODEL.naneasset.json`. The cooker samples eight azimuths and four elevations from LOD0. It writes color and opacity, object-space normals and surface depth, and material properties for lighting. Newly baked impostors respond to the current sun, sky and local lights. Re-bake older color-only impostors to supply this lighting data.

Enable **Renderer → Spherical tree impostors**, use **Settings → Graphics → Distant tree impostors** in the game, or pass `--spherical-impostors on`. Impostors work with both geometry modes. The **Impostor switch diameter** slider sets the projected tree diameter from 8 to 256 pixels. A higher value switches closer to the camera. The editor saves it with the scene, and the graphics menu can override it for the current game session. The default is 48 pixels. With LOD fading enabled, the transition to the 20-triangle shell spans ±12.5% around this value (54 to 42 pixels at the default). With fading disabled, the tree switches at the selected diameter.

**Leaf alpha mask** in the Renderer panel and the in-game Graphics settings controls cutouts on masked foliage cards. **Always** uses the material’s alpha mask at every distance and is the default. **Up to distance** makes the cards solid from the selected camera distance onward. The slider starts at 100 m and covers 1–5000 m. **Off** makes the cards solid at every distance. Depth and shadow passes follow the same camera distance. Spherical impostors keep their baked silhouette in all three modes. The editor saves the setting with the scene. In-game changes apply to the current session.

## Experimental mesh shaders

Select `--mesh-shaders vegetation`, `terrain` or `on` (both) in the game or editor. Use `--mesh-shaders off` for the indexed baseline. A project can save the same string in its `mesh_shaders` manifest field. Other projects start with indexed geometry. In a project with mesh shaders enabled, the **Mesh shaders** checkbox in **Renderer** switches drawing paths immediately for the current session.

The Vulkan path groups the authored triangles of each material and LOD into meshlets of up to 64 vertices and 96 triangles. The mesh stage also rejects rigid meshlets outside the camera frustum using a conservative sphere. Camera visibility, LOD fades, impostors and shading use the same scene data in both paths. Terrain here means imported landscape tiles with a detail material, including Forest Steppe. The color pass uses mesh shaders on supported devices with GPU visibility and Mesh LOD. Shadow, depth-only, wireframe, skinned and SPOM draws retain their indexed pipelines. The benchmark JSON records the selected device path in `mesh_shaders`, the number of mesh draw calls in `mesh_shader_draws`, and the landscape subset in `mesh_shader_terrain_draws`.

## Depth prepass and foliage

**Performance → Depth prepass** and `--depth-prepass auto` use the scene to choose the pass. The renderer counts instances of alpha-masked foliage sections when it builds the scene. At 1,024 or more it selects a full prepass for solid rendering without MSAA. The count stays stable when the camera turns. MSAA cutouts need per-sample coverage during color rendering. The existing automatic rule for clustered lighting still applies.

Overlapping leaf cards can cover the same pixel many times. The full pass first writes depth with the alpha mask and LOD dither. Depth equality then rejects hidden fragments before costly lighting. The extra geometry pass costs time even where there is little overlap. Compare `--depth-prepass off`, `partial` (terrain and primitives) and `full` on the same view. The runtime MCP tool `render.set_depth_prepass` accepts the same four modes including `auto`.

The benchmark reports `depth_prepass_requested` and `depth_prepass_actual`. The GPU geometry interval **includes** `average_gpu_depth_prepass_ms`. The visible triangle count describes the selected geometry. It does not measure fragment overdraw or sum work across depth, color and shadow passes.

## Wind across LODs

Use **Window → Weather → Wind** to set heading and speed in projects with Weather and Vegetation. A speed of zero returns vegetation to rest. Tagged static vegetation uses one height range for trunk, leaves, all six mesh LODs and the spherical shell. The root stays fixed. Taller plants flex less relative to their height. Authored grass materials retain their own wavelength, response and wave speed. World vegetation follows the weather heading. Standalone grass materials retain their authored heading.

Indexed geometry, mesh shaders and cluster cuts use the same displacement function. Each instance estimates maximum projected travel using wind strength, scale, camera depth, projection and render height. Wind evaluation stops at 0.35 render pixels and fades to full strength at 1.35. Nearby branches get an additional ripple above 3.5 pixels of tip travel. The shell keeps the broad sway. Temporal rendering also evaluates the previous position with the previous transform and wind.

Shadow maps use the light's texel size. With cascade caching enabled, wind alone triggers a refresh when estimated travel since the last draw reaches 0.2 texels. Subpixel casters can keep their cached shadows. Changes to light, camera and scene geometry can still invalidate tiles. Use `--shadow-cache full` as a reference when checking a moving shadow edge.

## Inspecting triangles

The editor and game window titles show the current triangle count as `tris`. Press **F4** or enable **Wireframe (F4)** in Scene View to overlay the selected geometry. The overlay shares the visibility and depth of the color draw. Use `--wireframe` to start with it enabled on a device supporting non-solid fill.

## Planting presets

A `vegetation_preset` node groups a planting region, deterministic layer patches and reusable stands. The inspector exposes density, the seed, the center and size of the region, mask offsets and elliptical clearings. Stand definitions retain per-tree variation in scale and rotation. Editing or moving a preset updates instances from the stored seeds and takes part in scene undo and redo. A project can increase `scene_draw_capacity` from 100001 to 131072 when it needs extra visible material sections and impostor draw records.
