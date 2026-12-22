# TressFX strands in Nane

Character Studio fits a style to a character offline. A game draws the baked
rest mesh, can move selected free locks with a Vulkan compute pass and can
expand additional individual hairs from the deformed surface up close. No
plugin, separate asset loader or AMD device is required. Static content and
models without a `tressfx` block do not dispatch this pass.

## Use in a game

1. In Character Studio enable **TressFX in game** on an eligible style, bake
   and save the character. Publish the saved model and its referenced mesh,
   skin, optional morphs, materials and textures together.
2. Put that model on a visible actor with an **Animator** component. A clip
   is optional. The gameplay system submits the bind pose when the actor
   has no clips. A custom game can instead submit skinning matrices through
   `Renderer::set_skinned_model_pose`. A static prop without a pose keeps
   the baked silhouette and root material, without allocating simulation state.
3. Ship using this engine build. The game loader reads the same `tressfx`
   metadata from `content.nanepak`. Keep the engine shaders and
   `engine/LICENSES/TressFX.txt` in the distribution. Existing exports must
   be rebuilt to pick up new shader binaries.

For an offscreen check launch the shipped game with `--mcp-stdio`,
`NANE_OFFSCREEN_CAPTURE=1`, `SDL_AUDIODRIVER=dummy` and
`NANE_PROFILE_HAIR=1`. Wait for `debug.get_state` to report
`render.assets_pending=false` and check `render.skinning_active_nodes`.
Use `debug.reset_metrics`, sample several frames and read
`gpu_tressfx_ms` in `debug.get_metrics`. A negative time means the interval
was unavailable, for example when the camera is outside the simulation
range. Use `capture.screenshot` for a matching view with each setting.

### Change quality while the game is running

Use the game MCP tool `render.set_hair` with one of these argument objects.
The change applies to all actors in this renderer, including actors that
already have a pose. The default is the highest mode allowed at startup.

| Arguments | Visible result on an eligible nearby actor |
| --- | --- |
| `{"mode":"mesh"}` | Skinned geometry, materials and root relief |
| `{"mode":"motion"}` | Mesh plus simulated guides and bindings |
| `{"mode":"full","fiber_fraction":0.5}` | Motion and half the extra fibers |
| `{"mode":"full"}` | Motion and the full authored fiber budget |

`fiber_fraction` is in [0, 1] and defaults to 1 for each call. Fractional
budgets round to the nearest hair per actor. A strip group may use a
second indexed draw to distribute the remainder. The screen cost can
also depend on overlap, coverage and the number of segments per strip.
Changing the fraction leaves the guide dispatch and the mesh unchanged.
A live switch leaves GPU resources allocated. The startup environment
settings below limit the available modes.

In C++ use `Renderer::set_hair_render_settings({HairMode::full, 0.5F})`.
A false return leaves the settings unchanged, for example if motion was
disabled at startup. Read back `hair_render_settings()` and
`hair_draw_stats()`. MCP exposes both via `debug.get_state` at `render.hair`.
Allow a new frame to be recorded before comparing `simulated_nodes`,
`guides` and `fibers`. These counts describe issued work before GPU
visibility and occlusion. A face with attached fibers can have zero
simulated guides. Distance thresholds still apply in all modes.

## What comes from AMD

The implementation adapts the MIT-licensed
[TressFX 4.1.0 sources](https://github.com/GPUOpen-Effects/TressFX/tree/ba0bdacdfb964e38522fda812bf23169bc5fa603).
[Simulation helpers](../shaders/third_party/tressfx/TressFXSimulation.hlsli)
provide integration, mobility, distance constraints and quaternion operations.
[Lighting](../shaders/third_party/tressfx/TressFXLighting.glsl) ports the
shifted two-lobe lighting factors.
[Rendering](../shaders/third_party/tressfx/TressFXRendering.glsl) adapts
the view-facing expansion and pixel coverage of a subpixel fibre. Keep
[the notice](../LICENSES/TressFX.txt)
with source distributions, the tools SDK, applications and game bundles.
The notice covers these portions of AMD code. No sample models, textures,
Cauldron framework or separate TressFX runtime library are distributed here.

Nane supplies the [compute adapter](../shaders/tressfx.comp.hlsl), model data,
binding of plaits to their driver curves, material textures, skinning, depth,
shadows and transparency. This subset uses Nane's opaque hair cores and
depth-tested transparent fringes. It does not implement AMD's PPLL, SDF
collision, hair file importer, demo framework or a strand-to-strand solver.

## Baked model contract

The optional block belongs to the skinned `.naneasset.json`. A minimal example
for one 16-point guide with one follower uses 64 consecutive vertices beginning
at vertex 400. Indices are zero-based in the complete mesh.

```json
{
  "generate_lods": false,
  "prebaked_lods": true,
  "tressfx": {
    "version": 3, "first_vertex": 400, "guides": 1, "followers": 1,
    "particles": 16, "damping": 0.19, "stiffness": 0.5,
    "gravity": 1, "wind": 0, "distance": 6, "clearance": 0.001,
    "fibers": 6, "fiber_radius": 0.00004, "fiber_distance": 2
  }
}
```

* A guide is a sequence of left/right vertex pairs ordered root to tip.
  Its followers immediately follow it in the same format. The next guide
  starts after that whole group. Each pair encodes the real rest position,
  width, normals, tangent and atlas UVs. All live vertices must be referenced
  by a `strand_hair` material at LOD0. Other materials must never use them.
* Version 1 uses eight pairs per strip. Version 2 has eight pairs and a
  required `bindings` array. Version 3 requires `particles` equal to 8, 16
  or 32 and may include bindings. `guides` ranges from 1 to 8192 and
  `followers` from 0 to 4. The 64-lane workgroup solves 8, 4 or 2 guides.
* An optional entry such as `"bindings":[{"first_vertex":100,"vertex_count":300,"guide":0}]`
  makes vertices [100,400) follow the indicated guide as a woven cross-section.
  Use 1 to 24 ordered, non-overlapping ranges preceding the first strip.
  The earliest must be within 320000 vertices of the first strip.
* In version 3, `fibers` is a requested 0 to 32 children per guide or surface
  strip. Zero or absence disables children. Radius is 0.000005 to 0.00025 m,
  default 0.00004 m. Distance is 0 to 20 m, default 2 m. All guide vertices
  must share one hair submesh for this pass.
* For plaits with children, a binding can also contain `bands`. Its three
  entries describe the lobes, each with an `offset` relative to the start of
  the binding, `rows` (2 to 512) and `stride` vertices per ring (odd, 3 to 33,
  including the duplicate UV seam). The ordered, disjoint ranges must fit
  the binding and share the same hair submesh as the guide. Every adjacent
  pair before the seam carries a strip. The seam never produces a second
  copy of the first strip. Here is one binding with 300 attached vertices.

  ```json
  {"first_vertex":100,"vertex_count":300,"guide":0,
   "bands":[{"offset":0,"rows":6,"stride":15},
            {"offset":90,"rows":6,"stride":15},
            {"offset":180,"rows":6,"stride":15}]}
  ```
* An optional version 3 `attached` array carries 1 to 20 facial groups.
  Each group uses `first_vertex`, `particles` (2 to 32 pairs per guide),
  `guides` (1 to 12000), `fibers` (1 to 8) and `radius` (0.000005 to
  0.00025 m). Each group is contiguous with no followers. Ranges must be
  ordered, disjoint, on the same material, and precede any binding or
  simulated strip. The total of `guides * particles * fibers` for these
  groups must fit 131072 pairs. They use the original skin and face morphs.
  Facial detail alone uses `guides`, `first_vertex`, `followers` and
  `fibers` set to 0 on the parent block and `particles` set to 8.
  This case has no compute dispatch and needs no simulation history.
* Version 3 also accepts an optional `contacts` array of 1 to 32 spheres.
  For example, `{"vertex":210,"radius":0.063,"inset":0.05}` follows skinned
  vertex 210. The centre lies 50 mm behind the current surface normal and
  the sphere adds 13 mm of clearance at this sample. Radius must be in
  [0.001,0.5] metres, inset in [0,radius]. Use vertices outside the entire
  interval from the first binding through the last follower. Each record
  takes 12 bytes between skin weights and the optional morph stream.
  A workgroup caches the skinned centres before projecting the free points.
  These local approximations can miss objects beyond their sampled area.
* Keep the vertex order fixed. Use a single LOD or precomputed index ranges,
  including empty distant ranges for fine face hairs. Runtime LOD generation
  and separately authored meshes are incompatible with these offsets. If an
  exporter inserts face morph vertices, rebase every strip, group, binding
  and contact vertex.
* `damping` and `stiffness` are in [0,1], `gravity` in [0,3], `wind` in [0,32].
  Distances are in metres for a full-scale character. The upper bounds for
  `distance` and `clearance` are 100 and 0.025. Zero distance disables motion.
  Clearance limits travel into a local contact plane fitted in the rest pose.
  Large changes of costume, pose or collision volume can still cause clipping.

## Rendering

Skinning writes the rest pose. A compute dependency makes it available to
the guide pass. The solver pins the first two particles, applies velocity shock
propagation, local and global shape matching, four even/odd length iterations
and a bounded contact correction. It advances at 90 Hz with up to four ticks
per submitted frame. On a frame without a tick, the renderer still applies
the new skin transform. History is transformed from the previous submitted
node frame into the current one. A jump over 16 cm per sample or a frame time
over 150 ms resets history. The inertial tip offset is limited to 38 mm in
model space. Contact projection can extend the correction to 60 mm.

Followers keep their baked offsets. A second compute dependency precedes
the plait pass when a model has bindings. It maps the nearest point of the
rest guide to the deformed curve and rotates the cross-section. A final
compute-to-vertex-input barrier covers the rendered mesh. Both packed and
floating-point formats use the existing pair of temporal skinned pools.
History consumes `guides * particles * 2` vertex strides in **each** pool,
independent of follower count. Each particle stores nine floats. Plaits also
store three floats for the displayed displacement, including frames between
ticks. The binding pass smooths this displacement along a plait touching
the body. No per-frame GPU allocation or CPU readback of guide positions
is needed.

At the simulation distance the character returns to normal skinned rendering
with 10% hysteresis. At the default 6 m, an active character exits at 6.6 m
and re-enters below 6 m. The distance is to the character bounds centre.
Newly visible, relocated and reactivated slots seed their history. A slot
without enough additional history space still draws its rest mesh if the mesh
itself fits. Index LOD reduces raster work. It does not reduce the number of
simulated guides within this distance.

The [fibre vertex shader](../shaders/tressfx.vert) reads adjacent left/right
positions from the same skinned vertex pool. One instanced indexed draw
expands children along the guides, followed by one per declared lobe on
deformed plaits. It reuses compatible LOD0 indices or builds a private index
buffer during asset preparation. Both batch and individual uploads account
for that buffer. No child vertices or child histories are stored.
The number per strip is capped so the product with the total guide,
follower and surface pair count stays at or below 524288. A guide's
followers contribute baked strips, without another set of generated children.

The children have deterministic colour, curl, separation and taper.
Opacity fades over the final 40% of the smaller of the fibre and simulation
distances. They need an active simulation slot. The rest mesh supplies
silhouette, depth cores and shadows even where this transparent pass fades
out. Individual children do not cast shadows or have separate motion history.
Each facial group has a separate indexed draw. On a facial-only model
the fade range is `fiber_distance` and the skinned pose is sufficient.
Set `NANE_TRESSFX_DETAIL=0` to retain motion with no generated children or
`NANE_TRESSFX=0` to use the baked mesh alone. Neither setting changes the
asset. Missing optional metadata selects ordinary skinned rendering.

An atlas uses `strand_hair`, alpha mask, metallic factor 1 and a nonzero
blue texture channel to select the dual-lobe fibre path. R is occlusion,
G roughness, B transverse flow centred at 0.5 and A the shaft ID. The base
texture carries colour and coverage. Rougher, shorter roots may instead use
a standard dielectric. See [masked displacement](MATERIALS.md) for SPOM.

## Reproduce on Windows x64

Rebuild shaders from the repository with `scripts\compile_shaders_windows.ps1`.
Use `-TressFxOnly` for DXC compute, skinning and fibre expansion, `-ModelOnly` for the hair
lighting permutations and `-SpomOnly` for all relief passes. Validate the
versioned SPIR-V 1.5 files with `spirv-val --target-env vulkan1.3`.
Rebuild the engine and export a matching [NaneTools SDK](ENGINE_MODULES.md)
before building Studio.

The opt-in benchmark loads a published model using the game renderer. Run
from a disposable working directory with absolute engine and asset paths.

```powershell
cmake --build C:\GDF\nane\build\windows-release --target nane_groom_benchmark
$env:NANE_OFFSCREEN_CAPTURE = '1'
$env:NANE_TRESSFX_FIXED_STEP = '1'
$env:NANE_BENCH_HEAD = '1'
$env:NANE_PROFILE_HAIR = '1'
$exe = 'C:\GDF\nane\build\windows-release\bin\nane_groom_benchmark.exe'
$env:NANE_TRESSFX = '1'
& $exe C:\Game\assets characters/body/body.naneasset.json 960 79 0.70 - 4 1.58 packed
$env:NANE_TRESSFX = '0'
& $exe C:\Game\assets characters/body/body.naneasset.json 960 79 0.70 - 4 1.58 packed
```

Use fresh processes for each mode. Fixed step supplies a 60 Hz animation input
without throttling presentation. Unset it in games. The six arguments after
the model are measured frame count, yaw, orbit radius, optional PNG path,
pitch and focus height. The last argument selects `packed` or `full`.
The tool warms up for 120 frames. PNG readback is outside the measured range.
`NANE_BENCH_NODE=1` rotates the scene node. With `NANE_BENCH_HEAD=1`,
use `NANE_BENCH_NOD=1` for pitch or `NANE_BENCH_LEAN=1` for roll. The
default head turn uses yaw. `NANE_BENCH_FROZEN=1` holds the
pose. `NANE_BENCH_SEQUENCE=1` with a PNG path samples 40 frames.
`NANE_BENCH_CPU` and `NANE_BENCH_GPU` select a visibility backend.
`NANE_BENCH_AA` selects `off`, `smaa`, `t2x`, `msaa2x`, `msaa4x` or `fsr3`.
`NANE_BENCH_WBOIT=1` tests weighted blended transparency with SSS disabled.
Use `NANE_BENCH_RESOLUTION=1080p` for 1920 × 1080. Other values are
`720p` (default), `1440p` and `2160p`. The optional `NANE_BENCH_CROWD=1`
places 12 copies in three staggered rows separated by 2 and 3 metres. The
actors share an asset and the same animated pose, with independent skinning
and simulation. A useful orbit for this test is `960 42 2.5 - 18 1.45 packed`.
Check the number of actor IDs in `visible_hair` for the chosen camera.
Set `NANE_BENCH_FIBER_FRACTION=0.5` to test half the extra fibers in full
mode. Check `hair_draw` in the output for actual counts on the last frame.
`runtime_fibers` is the capped capacity of the asset before culling or
environment overrides. Compare the full result, motion only and disabled
cases in fresh processes at a fixed pose, camera, AA method and resolution.

`NANE_PROFILE_HAIR=1` enables GPU timestamp ranges. `tressfx_ms` measures
the guide and binding dispatch interval. `hair_color_ms` covers the opaque
strand colour pass, excluding skinning, shadows, transparent fringes and
ordinary dielectric SPOM. The profile changes pass grouping. For a total
cost comparison repeat with profiling disabled on the same baked mesh,
interleave at least three runs per mode and compare `gpu_ms` plus `frame_ms`.
Reported FPS here describes an isolated offscreen scene.
