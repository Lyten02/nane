# Engine Gameplay & Content API Reference

This document describes the reusable C++23 core engine APIs available for game projects without modifying core renderer internals or embedding project-specific gameplay logic into the engine.

See also [CONTENT_PIPELINE_CONTRACT.md](CONTENT_PIPELINE_CONTRACT.md) for the Blender/glTF export JSON schema (`asset_manifest.json`, `scene_layout.json`, `animation_manifest.json`).

---

## 1. Coordinate System & Units

- **Units**: metric meters (`1.0` = 1 meter), radians internally in C++ physics/controllers.
- **World / Runtime Axes**: right-handed, `+Y` up, `+Z` forward for authored characters and directional assets (`yaw = 0` points along `+Z`).
- **JSON Quaternions**: serialized as `[x, y, z, w]` arrays in content manifests (converted cleanly to/from `glm::quat(w, x, y, z)`).

---

## 2. Authoritative Runtime Simulation Pipeline (`GameplaySession`)

Headers: [`src/gameplay_session.hpp`](../src/gameplay_session.hpp), [`src/gameplay_framework.hpp`](../src/gameplay_framework.hpp)

`GameplaySession` provides deterministic ordering across 5 per-frame stages (`dt = clamp(delta_seconds, 0.0f, 0.1f)`) and supports opt-in project customization with zero per-frame heap allocations:

1. **Stage 1 — Input & AI** (`on_input_ai`)
2. **Stage 2 — Movement & Physics** (`AnimatedCharacterController` or `CharacterController`, `on_movement_physics`, `PhysicsWorld::step`, trigger & entity updates)
3. **Stage 3 — Transforms & Child Attachments** (`RuntimeTransformRegistry::sync_outputs` updating live `CollisionWorld` colliders + `Renderer` transforms, `on_post_transforms`)
4. **Stage 4 — Animation & IK** (`AnimatorRuntimeSystem::update` reading updated live world matrices, `on_post_animation`)
5. **Stage 5 — Camera, Spatial Audio & UI Overlay** (`ThirdPersonCamera` or `GameplayUpdateContext::set_camera_pose` / `set_camera_angles` overrides, `GameOverlayCanvas`, `Renderer::set_game_overlay_vertices`, `AudioEngine` spatial sync from `RuntimeTransformRegistry`)

### Project Customization Hooks

- `GameplaySession::set_player_setup(const GameplayPlayerSetup&)`:
  - `custom_player_node`: bind a scene node instead of spawning the default `"Runtime Player"` cube.
  - `disable_default_player_cube`: opt out of automatic cube creation.
  - `use_animated_character` & `animated_character_config`: switch on `AnimatedCharacterController`.
  - `spawn_position`, `spawn_yaw_radians`, `initial_input_context`.
- `GameplaySession::relocate_player(feet, facing_yaw)` moves the active unattached player during the input callback. It resets both movement controllers and the listener's velocity history. Angles are in radians. A non-finite spawn or a player attached to another node returns `false` and preserves the current pose. Set the camera direction through the project's usual camera hook.
- `GameplaySession::set_default_camera_look_enabled(bool)` and `GameplayUpdateContext::suppress_default_camera_look`: allow project modules to suppress built-in `ThirdPersonCamera` mouse/stick orbit during cutscenes, custom cameras, or alternate control modes.
- `GameplaySession::set_extension_callbacks(const GameplayExtensionCallbacks&)`:
  - Stateless C function pointers + `void* user_data` for `on_start`, `on_stop`, `on_input_ai`, `on_movement_physics`, `on_post_transforms`, `on_post_animation`, `on_camera_audio_overlay`, `on_save_project_state`, `on_load_project_state`, `on_query_debug_state`.
- `GameStateSnapshot::custom_project_json`: persisted under `"project_state"` in save files via `save_game_state` / `load_game_state`.

---

## 3. Authoritative Transform Hierarchy & Sockets (`RuntimeTransformRegistry`)

Header: [`src/runtime_transform_registry.hpp`](../src/runtime_transform_registry.hpp)

- Register runtime nodes (`register_node`, `register_node_pose`) and local sockets (`register_socket(owner, name, local_pose)`).
- Attach rigid children (`attach_child`, `attach_child_to_socket`) for articulated props, attachments, or mounted characters with cycle detection.
- Query world transforms (`world_matrix`, `world_pose`, `socket_world_matrix`, `socket_world_pose`) or call `sync_outputs(&collision_world, &renderer_sink)` once after transform updates.

A scene node carrying a point or spot light can use the same runtime transform binding as a mesh. Register its scene node ID with the transform registry and update its world transform through the game module. On synchronization the Vulkan backend moves the light to the world translation. A spotlight also follows its local negative Z axis. Colour, luminous intensity, range and cone angles continue to come from the scene. A light on a moving vehicle and a lamp transferred between two rooms can both use this path.

Common socket naming conventions:
- Character limbs & IK contacts: `hand_l`, `hand_r`, `foot_l`, `foot_r`, plus arbitrary project-defined mount sockets.

---

## 4. Animated Character & Root Motion

Headers: [`src/animated_character.hpp`](../src/animated_character.hpp), [`src/skeletal_animation.hpp`](../src/skeletal_animation.hpp)

- `AnimatedCharacterController`:
  - Data-driven `CharacterClipBinding` slots for `idle`, `walk`, `run`, `stop`, `turn_left`, `turn_right`, `jump`, `fall`, `land`, plus explicit `root_motion_bone` and `set_override_clip`.
  - Root-motion deltas are extracted via `extract_root_motion_delta(skeleton, bone_idx, ...)` and resolved against `CollisionWorld::resolve_capsule`.
- `AnimatorRuntimeSystem::set_root_motion_bone(SceneNodeId, std::string_view)`: specifies the root-motion bone per animator node; root-motion translation is reconciled against `CollisionWorld` capsules during `update`.
- Renderer skeletal draws lock skinned assets to LOD0 with expanded bounds to prevent bone/LOD popping artifacts.

---

### Moon

Game modules can edit `SceneDocument::weather.moon` (`MoonSettings`) during play. The daylight clock and the selected phase determine position and tilt. The phase stays fixed across midnight. The editor and runtime expose the same controls via [weather.set and weather.get](ENVIRONMENT.md#moon). Rebuild native game modules against the updated SDK because the scene layout changed.

`SceneDocument::weather.starlight` controls the contribution of stars and the Milky Way to surface and fog lighting. It defaults to `true`. Setting it to `false` keeps the visible night sky and moonlight. `weather.stars.fill` scales this illumination when enabled. `weather.stars.brightness` and `weather.stars.milky_way` control the visible star field and the galactic band independently of the lighting switch. Each level is a whole percentage from 0 to 100 and defaults to 100.

### Project surface shaders

The optional `surface_shader` manifest field names a family in `assets/shaders/<family>`. Use 1 to 64 ASCII letters, digits, underscores or hyphens. Without this field the renderer loads stock stages. Both hosts and the ship tool use the same [variant list](../src/surface_shader.hpp). Supply the full set and validate it with `spirv-val --target-env vulkan1.3`. Shipping checks the expected stage and `main` entry point for each binary.

Compile the SDK templates with `NANE_PROJECT_SURFACE=1` and your project include directory. Implement `shadeProjectSurface` and `projectSurfaceOpacity` in `project_surface.glsl` following the calls in [editor_model_fragment.glsl](../shaders/editor_model_fragment.glsl). Standard model materials can supply a `surface_layer` integer from 1 to 255. Zero skips shading. The custom snow stages include `project_snow_vertex.glsl` and `project_snow_fragment.glsl`. These expose `snowMaterial` and `snowShadingNormal`, including a writable roughness argument.

Pass [SurfaceData](../src/project_surface.hpp) to `ctx.set_surface_data`. The lighting set reserves storage binding 20 for up to 1 MiB of project-defined data. The renderer copies the aligned header and optional static tail before returning. For subsequent updates with the same header size, omit the tail to reuse it. An empty submission zeroes the buffer and clears any tile. Shaders should handle all-zero data before the first submission and after Play stops.

### Snow cover in Weather

Query `nane_service<WeatherChannelV1>(host.services, "nane.weather.snow")` for the optional standard Snow channel. Read blended precipitation from `ctx.precipitation()` and the scene settings from `scene.snow_cover`. The project owns the simulation, history, contacts and materials.

### Authored spot visibility and shadows

The optional `nane_spot_visibility_v1` export follows [SpotVisibilityFn](../src/punctual_light.hpp). Play supplies the game instance ID and Edit supplies the V2 lighting preview ID. For each frame the module receives the borrowed authored light span before night filtering and shadow assignment, along with a zeroed `SpotVisibility`. Call `output.enable(i)` for each desired spot in that span. Indices belong to the current frame only. Point lights and runtime lights keep their existing scattering path.

Set `detail_m` and `cone_m` to the end distances of detailed scattering and the projected cone in snowfall. Set `halo_m` and `halo_gain` for the weather-independent luminous core and halo. All distances are from camera to emitter in metres. Zero disables a component. The last 30% of each range is a smooth fade. Set the cone distance beyond the detail distance for a continuous transition. Non-finite or negative settings discard the profile for this frame. Lights outside the profile retain the default scattering behaviour. Selection is independent of shadow maps, indirect lighting and scene order. Visibility never turns a switched-off light on.

A project can optionally export `nane_select_spot_shadows_v1` with the [SelectSpotShadowsFn](../src/punctual_light.hpp) signature. Play passes the gameplay instance ID. Edit passes the lighting preview V2 instance ID when the project enables `editor_light_preview`. The callback receives the current camera and active authored spots compatible with the vertical shadow projection. It writes indices into the candidate span in priority order and returns the number written. Both spans are borrowed for this call only. Respect the output span size, which accounts for the available image layers. The renderer drops duplicate or invalid indices and rejects an oversized result. Without a callback the renderer uses eligible lights marked with `cast_shadows` in scene order, subject to the available layer count. A callback can explicitly return an empty selection. A frame slot reuses its raster depth array until the projection or the caster footprint changes.

`PunctualLight::voxel_gi` and `RuntimePointLight::voxel_gi` select individual contributors to voxel indirect lighting. Direct light and shadow selection remain active independently. Scene and prefab files default to enabled if the field is absent. The global `LightingSettings::voxel_gi` gates the voxel pass. MCP node creation and updates accept `affect_gi` for both light types and `cast_shadows` for spots. The runtime light layout changed in C++ module ABI 24.

## Editor panel contributions

Publish a version 1 service named `nane.editor.panel.<unique-id>` from a V2 plugin. Its [NaneEditorPanelV1](../src/nane_editor_panels.h) table names the destination window and, optionally, the nested tab such as `Inspector` and `Physics`. Several services may target the same panel. The editor invokes each provider only while that area is visible and scopes its widget IDs. Use `editor_panels::begin` and `editor_panels::begin_tab` for new native panels.

The same tables can be returned by an already loaded project module via the optional `nane_editor_service_v1` export. The instance ID identifies the gameplay or lighting preview instance, with zero if no such instance exists. Return null after the last table. The host borrows data only while drawing the current frame. Keep ranges, labels, application and persistence in the provider. Drag widgets return live changes and `committed()` reports deactivation after editing. A choice or toggle commits when it changes. No ImGui objects cross this API.

Projects opt into **Weather → Snow cover** with `"editor_snow_preview": true` and export `nane_get_snow_preview_v1`. The editor syncs visible model transforms on scene revisions and copies changed data and tile rows before the next call. It destroys the preview before loading gameplay. The [GameSnowPreview](../src/game_module_api.hpp) table can supply up to 16 additional named numeric controls. Use lowercase ASCII letters, digits and underscores in unique keys. The editor copies this schema so controls remain available while the preview module is unloaded. Read overrides with `settings.value(control)`. Scene files, undo and redo, `weather.get` and `weather.set` use the same flat `weather.snow_cover` keys. Rebuild C++ modules for ABI stamp 23.

With a surface family and no authored test bed, `ctx.set_snow_tile` supplies absolute heights, compaction and soil in a [SnowTile](../src/project_surface.hpp). The first update and any move or layout change require a full tile. The uniform grid is 257 × 257 samples. The wide grid is 385 × 385 with `WideSnowGrid::offset` measured in multiples of the central spacing. X increases along a row and Z decreases between rows. Submit complete changed rows with the original layout, corner, spacing and `first_row`. The renderer rebuilds adjacent normals and uploads changed rows after the frame fence. Send an empty tile to remove it.

To draw several levels at the same XZ, keep a [SnowLayers](../src/project_surface.hpp) descriptor alive through submission and pass `layers.submission()` to the same callback. Set `update_bed`, `update_fixed` and `update_moving` independently. An empty updated batch clears just that batch. A plain empty tile clears all three. Submit up to 2048 fixed and 256 moving patches of 7 × 7 vertices in world space. Supply the XZ components of the unit normal and mark downward-facing vertices with `downward`. The project vertex hook decodes X from signed bits 6–15 and Z from signed bits 5–15. For patches, X bit 0 is clear and bit 1 indicates negative Y. Patches share the material, depth and directional shadow passes and leave ground height queries unchanged. The editor preview borrows the descriptor and both spans until it copies the result before the next callback.

For adaptive tessellation of a wide bed, set `SnowLayers::topology` and `update_bed` together. Supply a complete triangle strip index stream on each adaptive bed update. Use `UINT32_MAX` for primitive restart. Indices address the original grid in row order followed by `SnowTopology::extra` in world space. Keep the descriptor and its spans alive through the same submission window as the patches. Limits are 48,000 additional vertices and 1,048,576 indices including restarts. Color, depth and directional shadows share this geometry. A bed update without a topology restores the regular grid. Patch-only updates retain the last bed.

For renderer-generated adaptive geometry, submit a `ContactSnowGrid` bed through `SnowLayers::computed_submission()` with no custom topology. Set `SnowPrint::detail` to a nonzero value at contacts that need finer geometry. Start with a full tile, including when switching modes. Subsequent updates can replace complete rows. Height queries use the CPU samples immediately. Vulkan builds normals, classifies blocks, emits indirect triangle strips and refines marked blocks in the central 128 × 128 cells. Depth, shadows and color reuse the result. `debug.get_state` exposes the latest completed triangle count in `render.snow_grid_triangles` after the frame fence. A rejected submission can be retried with a full CPU tile and optional custom topology.

Projects can supply `snow_work.comp.spv` alongside their surface shaders. Submit `SnowLayers::work_submission()` with a borrowed `SnowWork`, a full contact grid and all three update flags when entering this mode. Later bed updates also require the complete grid. Use `SnowWork::update_contacts` for contact-only changes. Fixed and moving packets follow their respective layer flags. Each packet is a multiple of 16 bytes, bounded by `SnowWork::capacity`. CPU queries see the submitted base heights. Projects that require immediate deformed heights for gameplay must evaluate their own local contacts.

The Vulkan contract uses set 0 storage buffers. Binding 0 receives the final grid of packed `SnowPrint` records, binding 1 receives the vertex stream and binding 2 is reserved. Bindings 3, 4 and 5 supply the contact, fixed and moving packets. Binding 6 holds the undisturbed grid. Push constants are the XZ corner (vec2), spacing (float) and stage (uint). Stage 3 dispatches 49 × 49 groups for a 385 × 385 grid, using 8 × 8 local invocations. Guard excess lanes. Stages 4 and 5 dispatch one group per fixed and moving patch respectively. A patch contains 49 vertices of three float coordinates and a packed pair of signed 16-bit normal components. The fixed vertex offset is 385 × 385 + 64 × 64 × 49 and the moving offset adds 2048 × 49. These stages write disjoint regions and must be independent. Shadow and scene passes consume the same result. A missing shader rejects work submissions and permits fallback to `computed_submission()`.

A project surface family may also supply three repeatable snow textures beside the shaders in `assets/shaders/<family>/`. The fragment stage can read `layout(set=LIGHTING_SET,binding=21) uniform sampler2D snowMaps[3]`. In order, supply `snow_base_color.nanetexture.json` (base_color, sRGB), `snow_normal.nanetexture.json` (normal, linear) and `snow_surface.nanetexture.json` (data, linear). The project defines the data channels. Use cooked BC7 with a complete mip chain, up to 4096 per side. The normal content packer includes these textures. If all three are absent the slots reference a single 1 × 1 white texture. Check `textureSize(snowMaps[0], 0)` to select procedural shading. The renderer rejects partial sets.

### Snow contact

Enable **Separate snow test field → Enable test field** in the Weather panel to author a horizontal snow bed. The scene stores its world-space center, XZ size in metres and powder depth in `snow_surface`. For a walking character, place the bed at the height of the supporting collider. The field holds 513 × 385 height samples. Camera depth and directional shadows use the displaced mesh.

Game modules receive two callbacks through `GameplayUpdateContext::renderer_bridge`. On a planted foot, query `snow_height(context, world_xz)`, then pass the sole center, its forward direction in world XZ and pressure in (0, 1] to `press_snow`. A second height query gives the compressed surface for foot placement. Outside the field the height query returns an empty optional. A new Play session starts with fresh powder.

`weather.set` accepts `{"snow":{"enabled":true,"intensity":1,"blizzard":1}}`. Intensity controls flake density and refill rate. Blizzard strength adds crosswind and reduces visibility. Wind bearing follows the weather heading, including with the cloud layer disabled. Edit preview can freeze the flakes in place.

**Weather → Snow** exposes four integer percentages in `weather.snow`. The scene loader and `weather.set` accept `flake_size_percent` (25–250), `size_spread_percent` (0–200), `fall_speed_percent` (0–250) and `turbulence_percent` (0–250). Each defaults to 100. A spread of zero makes all physical diameters equal. Turbulence at zero leaves gravity and prevailing wind. Fall speed scales vertical descent. At zero, wind and eddies still move flakes. **Reset flakes** restores all four defaults.

## 5. Physics & Action Input Contexts

Headers: [`src/physics_world.hpp`](../src/physics_world.hpp), [`src/input_actions.hpp`](../src/input_actions.hpp)

- **PhysicsWorld**: rigid-body dynamics and raycasts (`apply_central_force`, `apply_force_at_point`, `apply_torque`, `apply_impulse_at_point`, `point_velocity`, `set_body_enabled`, adaptive CFL substeps, and `ignored_node` raycasts) reusable by arbitrary custom game controllers inside game modules.
- Construct `nane::PhysicsSimulation world(host.services)` with [physics_simulation.hpp](../src/physics_simulation.hpp). Check `if (!world)` before using it. Use `NaneVector3` for positions. The [Jolt DLL](../plugins/jolt) supplies boxes, spheres and pinned cloth at 120 Hz. Each world is independent of the session's `PhysicsWorld`. Register body nodes with the transform registry and submit cloth positions through the mesh skinning palette.
- Construct `nane::CardHair` with `host.services` and three `NaneGuide` values in head space. Check availability, then pass the world head pose to `update`. Apply its local offsets after skeletal animation. Call `reset` when reusing the groom. Destroy worlds and grooms before game unload. See [replacing physics](PROJECT_PLUGINS.md#replace-physics).
- Use `--project PATH --benchmark-gameplay --warmup 3 --duration 7` to include game callbacks, animation, physics and rendering in the same benchmark. The final log includes the module's debug state.
- **InputActionSystem**: context-isolated action/axis mapping (`InputContext::gameplay`, `InputContext::ui`, `InputContext::cutscene`, `InputContext::secondary`) with analog trigger/button values (`action_value(InputAction)`), normalized `move_axis()`, secondary-context 2D `secondary_axis()`, `look_delta()`, rumble motors, conflict detection, and JSON persistence.

---

## 6. Materials & 2D/Projected UI Overlay

- **Glass Materials** ([`src/cooked_model_asset.hpp`](../src/cooked_model_asset.hpp)):
  - `material_coverage_glass_bit` marks architectural/prop dielectric glass for physical specular reflection/transmission rendering.
- **UI Overlay Canvas** ([`src/game_overlay.hpp`](../src/game_overlay.hpp)):
  - `GameOverlayCanvas`: zero steady-state allocation 2D HUD renderer with `512x512` R8 SDF font atlas (`GameUiFontAtlas`, ASCII + Cyrillic + UI glyphs, `.nanefont.json` + PNG I/O), `draw_rect`, `draw_rect_outline`, `draw_rounded_panel`, `draw_line`, `draw_progress_bar`, `draw_arc`, `draw_crosshair`, `draw_text_px`, `draw_text_shadowed`, `draw_text_wrapped`, `measure_text_px`, `measure_text_wrapped`, and `project_world_indicator`.
  - Submitted automatically at the end of Stage 5 via `Renderer::set_game_overlay_vertices` with `VK_FILTER_LINEAR` and `GameUiPushConstants` SDF antialiasing (`shaders/game_ui.vert`, `shaders/game_ui.frag`).

---

## 7. Content Manifests & Cooker CLI

Headers/Tools: [`src/content_manifest.hpp`](../src/content_manifest.hpp), [`tools/nane_content_cooker.cpp`](../tools/nane_content_cooker.cpp)

```powershell
build/windows-release/bin/nane_content_cooker.exe `
  --export-dir <project>/assets/<pack>/export `
  --cooked-dir <project>/assets/<pack>/cooked `
  [--dry-run]
```

Validates `version == 1` schemas (`asset_manifest.json`, `scene_layout.json`, `animation_manifest.json`), imports deduplicated `.glb`/`.gltf` assets into `--cooked-dir`, and writes `cooked_catalog.json` atomically without mutating `--export-dir`.

---

## 8. C++ Game Module ABI v2 & SDK

Headers/CMake: [`src/game_module_api.hpp`](../src/game_module_api.hpp), [`src/game_module_loader.hpp`](../src/game_module_loader.hpp), [`cmake/NaneEngineSdk.cmake`](../cmake/NaneEngineSdk.cmake)

- **ABI v2 Contract**: Game DLLs export `nane_get_game_module_api_v2` with `api_version == NANE_GAME_MODULE_API_VERSION` (`2U`) and `abi_stamp == nane_current_module_abi_stamp()`, verifying pointer size, iterator debug level, and MSVC Debug/Release CRT compatibility across the DLL boundary.
- **Cross-DLL Error Reporting**: `configure_session(id, host, error_buf, error_buf_size)` writes UTF-8 diagnostics into caller-owned storage instead of returning heap-allocated `std::string` across CRT heaps.
- **Configuration-Matched SDK Linking**: `nane_engine` uses `DEBUG_POSTFIX "d"` (`nane_engined.dll` / `nane_engined.lib` in Debug, `nane_engine.dll` / `nane_engine.lib` in Release/ASan), and `NaneEngineSdk.cmake` selects the configuration-matched binaries strictly while setting `DEBUG_POSTFIX ""` on game module targets.
- **Shadow-Copy Hardening**: `LoadedGameModule::load` rejects non-regular files and symlinks on both the source DLL and temporary shadow-copy directories, and binds `bound_session_` cleanup to unload/failure paths before `FreeLibrary`.

---

## 9. Runtime Game UI, Localization & World Markers

Place a project font at `assets/ui/game.nanefont.json` with its referenced atlas PNG. The standalone host and editor Play mode use its metrics for layout and its texture for rendering. Projects without this asset use the built-in atlas.

Standalone games that implement their own pause, save and display controls can set `"project_keyboard_shortcuts": true` in `project.naneproject.json`. While that game module is active, the player delivers the mapped keys to the input action system and skips its global benchmark, fullscreen, Escape and quicksave handlers. Window close remains available. A custom menu can call `game_ui().request_quit()` or `request_restart()`.

For a project-owned save slot, `GameplaySession::load_checked_game_state` accepts a validator for the project JSON. It reads the file once and validates the same snapshot that it restores. Returning false preserves live state, skips the restore callback and returns the validator's error. Pass the current renderer's transform sink when restoring a rendered session.

Headers: [`src/game_overlay.hpp`](../src/game_overlay.hpp), [`src/localization.hpp`](../src/localization.hpp), [`src/game_ui_runtime.hpp`](../src/game_ui_runtime.hpp), [`src/scene_components.hpp`](../src/scene_components.hpp)

- **Resolution Scaling & Anchors (`UiScaler`, `UiAnchorPreset`, `UiScaleMode`)**: Scales UI elements from a `1920x1080` reference across `720p–4K` and ultrawide viewports using `fit`, `match_height`, `match_width`, or `pixel_constant` modes with configurable `safe_area_fraction` and 10 anchor presets (`top_left`..`stretch_fill`).
- **SDF Font Atlases (`.nanefont.json` + PNG)**: `GameUiFontAtlas::build_default_sdf()` generates a `512x512` signed-distance atlas with ASCII, Cyrillic (`U+0400..U+045F`), and UI glyphs. `save_game_ui_font_atlas_file` / `load_game_ui_font_atlas_file` serialize metrics and companion `.png` textures; `Renderer::set_game_ui_font_atlas` uploads custom atlases.
- **Localization (`LocalizationSystem`, `.naneloc.json`)**: Provides built-in English UI strings and project-defined locale tables, sorted binary-searched zero-allocation runtime lookups (`get`, `try_get`, `resolve`, `format_into` with `{arg}` placeholders), fallback locale chain, and directory loading from `assets/localization/*.naneloc.json`.
- **Runtime Menus, HUD & Dialogues (`GameUiRuntime`, `.nanedlg.json`)**: Dear ImGui-free in-game UI integrated into `GameplaySession`, standalone `Application`, and `nane_editor` Play mode:
  - Screens: `in_game` (HUD, crosshair, interaction prompt, toasts, subtitles, world markers), `main_menu`, `pause_menu`, `settings` (`graphics`, `audio`, `controls` with live keyboard & gamepad rebinding, `interface_loc`), and multi-choice `dialogue` graphs (`*.nanedlg.json`) that can set `GameplayWorld` variables.
  - CLI options: `--main-menu` starts the session on the main menu; `--locale <code>` selects the initial UI locale.
  - Custom game module compatibility: when a module attaches `on_input_ai` or `on_camera_audio_overlay` without calling `GameplaySession::configure_game_ui`, default auto-pause and built-in HUD drawing stay disabled so custom HUD/pause logic keeps control.
- **3D World Markers & Editor / MCP Integration**:
  - `UiMarkerComponent` (`objective`, `waypoint`, `interact`, `speaker`, `hazard`, `info`) projects 3D entity positions via `project_world_indicator` with off-screen edge clamping, distance fading, optional health bars, subtitles, and `dialogue_id` triggers (`"dialogue"` default gameplay behavior).
  - Editor tools: `Inspector -> UI Marker` section with undo support, docked `UI & Localization` panel, Play viewport hover/click cursor tracking, shipping validation (`ship_project` for `.naneloc.json`, `.nanedlg.json`, `.nanefont.json` + `.png`), and MCP tools `editor_set_ui_marker`, `editor_remove_ui_marker`, and `editor_configure_ui`.

---

## 10. Cutscene Sequencer, 3D Splines & Cinematic Camera

Headers: [`src/cutscene_sequencer.hpp`](../src/cutscene_sequencer.hpp), [`src/cinematic_camera.hpp`](../src/cinematic_camera.hpp), [`src/scene_components.hpp`](../src/scene_components.hpp), [`src/camera_projection.hpp`](../src/camera_projection.hpp)

- **3D Splines (`SplineComponent`, `evaluate_spline`, `build_spline_arc_table`)**:
  - `SceneDocument` nodes support optional `SplineComponent` (`Linear`, `Catmull-Rom`, `Cubic Hermite`, optional `closed_loop`, tension, per-control-point `roll_degrees` and `speed_scale`), saved in `.nanescene.json` and overridable on `.naneprefab.json` instances (`PrefabNodeOverride::spline`).
  - `build_spline_arc_table` and `map_distance_to_spline_u` provide constant-speed distance traversal; `closest_spline_u_to_world_point` projects arbitrary world coordinates onto a spline rail.
  - Built-in `"spline_mover"` gameplay behavior moves an entity along its referenced spline path with optional orientation alignment.
- **Cinematic Camera, Shake & Pose Blending**:
  - `CinematicCameraPose` extends `FlyCamera` (`roll_radians()` / `set_roll_radians()`) with dynamic vertical FOV, exposure offset EV, and `CameraFocusState` (`focus_distance_meters`, `aperture_fstop`).
  - `CameraShakeSystem` layers decayable trauma and clip-driven `CameraShakeParams` offsets/rotations/FOV pulses without heap allocations.
  - `blend_camera_poses` interpolates smoothly between gameplay and cutscene camera poses (`cut`, `linear`, `smoothstep`, `ease_in_out_cubic`).
- **Cutscene Sequences (`.naneseq.json`) & Runtime Playback (`CutsceneRuntimePlayer`)**:
  - `CutsceneSequence` stores `camera_cuts` (rail spline, look-at target, FOV/roll/exposure/focus/rail-u keyframe curves, blend-in easing), `camera_shakes`, `property_tracks` (transforms, `spline_distance_u`, light intensity scale, material colors/alpha, animator parameters, and `gameplay_float_var`), `animation_clips`, `audio_clips`, localized `subtitles`, and `event_keys` with `Constant`, `Linear`, `Cubic Hermite`, and `Cubic Bezier` curve interpolation.
  - `GameplaySession` integrates `CutsceneRuntimePlayer` with `--cutscene <id_or_path>`, `play_cutscene` / `stop_cutscene`, the `"cutscene_trigger"` behavior, optional simulation pause, temporary non-destructive scene node overrides restored on completion, letterbox + localized subtitle rendering via `render_cutscene_overlay`, and `InputContext::cutscene` (`cutscene_skip`, `cutscene_advance`).
- **Editor Sequencer, Viewport Gizmos, Shipping & MCP**:
  - `nane_editor` adds a docked `Sequencer` panel (multi-track `ImDrawList` timeline with scrubbing, Hermite/Bezier Curve Editor, track/clip/keyframe inspectors, Live Edit-mode preview with baseline scene protection), `Inspector -> 3D Spline` with undo support, and viewport 3D spline/handle/camera-frustum wireframes.
  - `ship_project` validates `.naneseq.json` files and copies referenced runtime audio clips cleanly.
  - MCP tools: `editor.scene.set_spline`, `editor.scene.remove_spline`, and `editor.sequencer.control` (total 55 MCP tools, plus `"spline"` node telemetry and `"sequencer"` status in `editor.get_state`).

---

## 11. Navigation, Pathfinding & NPC AI

Headers: [`src/navigation.hpp`](../src/navigation.hpp), [`src/npc_ai.hpp`](../src/npc_ai.hpp), [`src/scene_components.hpp`](../src/scene_components.hpp)

- **NavMesh Baking, `.nanenav.json` & Pathfinding (`bake_navmesh_from_scene`, `NavMeshData`, `NavigationRuntime`)**:
  - Bakes walkable navigation polygons and portal edges from static scene geometry (`ground`, `cube`, `model`, `ColliderComponent`) and procedural `terrain` heightfields respecting `NavMeshAgentParams` (`agent_radius`, `agent_height`, `max_climb_step`, `max_slope_degrees`, `cell_size`).
  - Serializes cleanly to atomic `.nanenav.json` assets with sandboxed asset-path validation.
  - `NavigationRuntime` performs zero-allocation steady-state queries (`find_path` using A* + String-Pulling Funnel smoothing, `project_to_navmesh`, and `compute_local_steering` for obstacle/agent avoidance).
- **Dynamic Obstacles & Off-Mesh Links (`NavObstacleComponent`, `OffMeshLinkComponent`)**:
  - `NavObstacleComponent` and enabled dynamic/kinematic `RigidBodyComponent` entities dynamically block affected NavMesh polygons and steer nearby agents around obstacles at runtime.
  - `OffMeshLinkComponent` connects disconnected navigation regions via directional or bidirectional `jump`, `drop`, `climb`, and `teleport` traversals with configurable cost/speed, persisted in `.nanescene.json` and `.naneprefab.json` (`PrefabNodeOverride`).
- **NPC AI, Behavior Trees (`.nanebt.json`) & Perception (`NpcAiComponent`, `BehaviorTreeAsset`, `AiPerceptionSystem`, `NpcAiRuntime`)**:
  - `NpcAiComponent` drives autonomous agents via either the built-in tactical FSM (`Idle`, `Patrol`, `Investigate`, `Chase`, `Attack`, `Search`, `Return`) or cycle-validated `.nanebt.json` Behavior Trees (`BehaviorTreeAsset` with 20 `BtNodeKind` composite/decorator/leaf node types, fixed-capacity `AiBlackboard`, and `make_default_tactical_behavior_tree`).
  - `AiPerceptionSystem` evaluates FOV vision cones occluded via `CollisionWorld`/`PhysicsWorld` LOS raycasts alongside wall-attenuated hearing from `GameplaySession::emit_ai_noise` and automatic `AudioSource`/impact sound events.
  - `GameplaySession` saves and restores full NPC AI runtime state (`npc_agents` array) in `.nanesave.json` checkpoints.
- **Editor Panel, Viewport Debug Overlay, Shipping & MCP**:
  - `nane_editor` adds a docked `Navigation & AI` panel, Inspector sections (`Nav Obstacle`, `Off-Mesh Link`, `NPC AI`) with undo/redo, and a `"Nav & AI"` viewport debug overlay rendering walkable polygons, portal edges, off-mesh links, dynamic obstacle bounds, active agent paths, and perception cones.
  - `ship_project` validates and packages referenced `.nanenav.json` and `.nanebt.json` assets alongside startup scene configurations.
  - MCP tools: `editor.scene.set_nav_obstacle`, `editor.scene.remove_nav_obstacle`, `editor.scene.set_off_mesh_link`, `editor.scene.remove_off_mesh_link`, `editor.scene.set_npc_ai`, `editor.scene.remove_npc_ai`, and `editor.navigation.control` (total 62 MCP tools, plus `"nav_obstacle"`, `"off_mesh_link"`, and `"npc_ai"` node telemetry and `"navigation"` status in `editor.get_state`).

## Silent standalone playtests

Launch the packaged Windows game with `--no-audio` to suppress sound for that process. The runtime skips audio initialization. The game can still advance cinematics, subtitles and objectives on its gameplay clock. For an MCP-driven run, pass `--mcp-stdio --no-audio` and check that `debug.get_state.audio_hardware_output` is false before sending input. Each concurrent process takes its own command-line setting.


## Project ocean shaders

A game can override the fragment stage for all of its ocean scene nodes. Set `"ocean_shader": "harbour"` in `project.naneproject.json`. Use letters, digits, hyphens or underscores, up to 64 ASCII characters. Omitting the field selects the built-in ocean.

Keep GLSL in the project's source tree. Compile the four fragment modules into `assets/shaders/harbour/`. The renderer resolves the family once at startup. Exit and restart the game after replacing a module. The game DLL and engine binaries can stay installed.

| Runtime module | Compile definitions |
| --- | --- |
| ocean.frag.spv | none |
| ocean_aa.frag.spv | NANE_SSS_TEMPORAL=1 |
| ocean_sss.frag.spv | NANE_SSS_OUTPUT=1 |
| ocean_aa_sss.frag.spv | NANE_SSS_TEMPORAL=1, NANE_SSS_OUTPUT=1 |

Use the built-in `shaders/ocean.frag` as the interface reference. Preserve the fullscreen vertex input, descriptor bindings, std140 frame layout, reverse-Z depth and outputs for each permutation. The stock shader demonstrates water transparency, motion vectors and subsurface attachments. The project override applies to the global ocean. Lakes, rivers and streams use the built-in finite-surface shaders. The weather sea state and the authored ocean sound volume also drive the stock audio mixer. Compile with glslangValidator targeting Vulkan 1.3 and SPIR-V 1.5, then run spirv-val against Vulkan 1.3. Nain Launcher Ship checks all four declared files and copies the binaries to the same relative directory.

Set `"temporal_anti_aliasing": true` to start a project in native-resolution SMAA T2x. An explicit command-line AA selection takes precedence.
