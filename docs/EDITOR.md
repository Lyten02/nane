# Scene editor

Open a project from Nain Launcher, or run `scripts\run_editor_windows.cmd --project <game-directory>`. The editor and game load the startup scene and its assets from the same project. Save with **Ctrl+S**, open a scene with **Ctrl+O**, and undo or redo with **Ctrl+Z** and **Ctrl+Y**.

## Workspace

The editor saves the workspace in the project's `imgui.ini` during use and on exit. **Window** reopens a closed panel. **Window → Reset editor layout** restores the default panel set and docking layout. It keeps the Material Editor open if it has unsaved changes.

New workspaces put **Scene Hierarchy** above the **Inspector** on the right. **Assets**, **Sequencer** and the other tools share the bottom dock. The main toolbar holds transform, coordinate space, snap, focus and Play controls. Choose **Window → Compact interface** to change spacing independently of the dock layout.

Under **View**, **Auto (grid without sky)** adds a world-space ruler to the background when the scene has no visible sky. **Scene** keeps the authored background. **Studio grid** replaces the sky with a neutral backdrop and a metre grid with ten subdivisions. Opaque objects, including ground planes, occlude it. Hide the ground plane in the hierarchy if you need to see the ruler below it. The ruler is absent from Play and Sequencer preview. Toggle viewport statistics with **F9**.

The workspace includes the main window's position, size and maximized state, open tabs, expanded tool sections, viewport overlays, wireframe, gizmo and snap options, the weather preview checkbox and Sequencer display settings. Play, fullscreen Scene View, sharing and unsaved edits do not resume. Scene data still requires **Save**.

Older layouts record docking without visibility. On the first launch, previously docked Weather, Participants and White Box panels reopen. Later launches respect explicit closures. Passing `--width` or `--height` overrides window placement for that session. MCP stdio sessions use `imgui.ini` in their working directory so tests can run with isolated settings.

## Measuring project startup

Set `NANE_PROFILE_STARTUP=1` before launching the editor or game to print elapsed milliseconds from process entry through the first successful presentation to stderr. The renderer reports device setup, scene resources and pipeline preparation. The first draw of a newly used material or render pass can require driver compilation.

On Windows the editor and games share a per-adapter Vulkan pipeline cache in `%LOCALAPPDATA%\nane\cache\vulkan`. The renderer checks the driver UUID when loading it. Existing project-local `pipeline_cache.bin` files can seed the cache. For an isolated measurement, set `NANE_PIPELINE_CACHE_DIR` to a new directory and use an empty working directory. The GPU driver and the operating system also maintain caches independently.

For a renderer comparison, set one of these environment variables to `0` before launch. Unset it to restore automatic selection. Keep the same scene, camera path, resolution, present mode and anti-aliasing settings across runs.

- `NANE_STATIC_SHADOWS` caches rigid opaque casters for unchanged sun projections. Moving casters still draw each frame that updates the tile. The additional depth atlas is limited to 4096 by 4096.
- `NANE_SPOM_VISIBILITY` stores the first displaced surface during the full single-sample depth prepass and reuses it in shading. This needs fragment primitive IDs and a sampled RGBA32_UINT color attachment (16 bytes per output pixel). MSAA and unsupported devices trace directly.
- `NANE_SKIN_RANGES` uses GPU camera and shadow draw counts to skin the required LOD vertex ranges when anti-aliasing is off. Temporal paths retain full vertex history.

## Scene and Play controls

| Action | Control |
| --- | --- |
| Fly around Scene View | Hold the right mouse button and use WASD. E/Q move vertically. Shift accelerates. |
| Adjust flight speed | Drag **Camera speed** in the Scene View toolbar, or open its options menu in a narrow view. The slider ranges from 0.1× to 100×. At 1× the camera moves at 6 m/s. Shift multiplies the selected speed by four. The editor remembers the setting per project. |
| Fill the screen with the rendered scene | F11 toggles fullscreen Scene View. In Edit mode, click or Shift-click objects and use the gizmo with W, E or R. Press F11 again to restore the editor layout. |
| Show or hide scene rendering statistics | F9 toggles FPS, CPU and GPU frame times, triangle and node counts, and render resolution in either view. |
| Select and frame an object | Click the object or its Hierarchy entry, then press F to frame the active object. Click empty space to clear. |
| Select a group | Shift-click in Scene View or Hierarchy to add or remove an object. Ctrl-click also works. The last added object is active. |
| Hide or show an object | In Edit mode, click the eye on the right of its Scene Hierarchy row. This toggles **Visible** in the Inspector and keeps your current selection. Ctrl+Z undoes the change. |
| Pick a scatter placement | With a layer or preset selected, Alt-click one of its instances in Scene View. |
| Move, rotate or scale | W, E or R. Choose World or Local space. Hold Ctrl for temporary snapping. |
| Duplicate | Ctrl+D in Scene View duplicates the selection and its descendants. |
| Delete | Press Delete in Scene Hierarchy, Inspector or Scene View to remove the selection and its descendants. Ctrl+Z restores them. |
| Test the scene | F5 enters Play. Pause freezes simulation. Stop restores the authoring snapshot and editor camera. |
| Release or capture the pointer in Play | Esc releases the cursor. Click the viewport to resume camera input. |
| Open a separate game window | Press F6 during Play. |
| Quick save or load during Play | F5 saves. Shift+F9 loads the quick save. |
| Test game movement | WASD moves, Shift runs and Space jumps. The game module may supply its own controls. |

In Edit mode, a click selects the nearest model surface under the pointer. Click through gaps in a mesh or alpha cutouts to select what you can see behind them. Shift-clicking empty space keeps the current group.

The active object has a mint outline and the other selected objects have blue outlines. The tint follows visible surfaces, including a selected folder's contents. The gizmo transforms the group together. Selecting a parent and child applies the transform only once.

The Inspector shows the selection count and edits the active node's transform, render and gameplay components. Use **Animation & Gameplay** for animator state, variables, events and save slots. Use **Assets** for model and material manifests, prefabs, textures and audio. Preview an audio asset through the UI bus. Use **UI & Localization** to edit project UI data.

## Import and place assets

In Edit mode, open **File → Import assets** (**Ctrl+I**), or drag files into Assets. The editor imports FBX, OBJ, glTF, GLB, DAE, PLY, STL and 3DS models, PNG, JPEG, TGA, HDR, BMP, DDS and EXR images, and WAV, OGG and FLAC audio. Import into a writable source project. Each file in a batch publishes to its own directory under `assets/`. Give the import a fresh name when the destination exists.

A model package contains a `.naneasset.json` manifest, a `.nanemesh` file, submesh ranges, separate material manifests and referenced textures. The static import path bakes source transforms. Use the character and animation pipeline for skinned content. The content guide specifies axes, units, socket names, layout and animation manifests. [Content pipeline](CONTENT_PIPELINE_CONTRACT.md)

Select the cooked model or prefab and choose **Add to Scene**, double-click it, or drag it into Scene View. Model placement centers the model on the ground near the camera with an explicit transform. A prefab instance gets new node UUIDs. Edit PBR factors in **Material Editor** and use Save or Revert. The `shoe_contact_sound` material field accepts a project-relative WAV, OGG, FLAC or `.naneaudio.json` asset. A triangle-mesh collider can distinguish surfaces inside the same model.

## Block out a level

Open **Scene → White Box**, select a floor, wall, ramp, block or stairs, and set its dimensions in meters. **Base height** places the work plane. **Placement snap** aligns the edges. Enable **Place in Scene View**, click to place pieces and press **Esc** to finish. The grid has one-meter lines and quarter-meter subdivisions. Stairs form a group that can be moved, duplicated or undone together.

In **Landscape → Open level generator**, enter a unique name, select **Generate new level**, then **Open generated level**. An 8- or 16-bit grayscale PNG supplies height, from black at zero to white at the configured relief. Without a heightmap, the seed generates a ridge. The grid long side accepts 2–1025 samples. The overview texture covers the entire landscape with +X to the right and −Z at the top. The near detail tile repeats at a physical scale, fades after **Fade starts** and disappears at **Overview only**. A neutral sRGB detail value is about 188/255.

```bat
build\windows-release\bin\nane_open_level.exe --assets ..\projects\my_game\assets --name valley --heightmap D:\Maps\valley16.png --overview D:\Maps\valley-color.jpg --detail D:\Maps\ground.png --samples 513 --size 4096 --relief 750 --tile-size 6 --fade-start 400 --fade-end 1200
```

The generator writes `assets/scenes/level_<name>.scene.json` and a corresponding `assets/landscapes/` package with a reusable 16-bit heightmap, tile meshes, material and textures. Adjacent tiles share boundary heights, normals and UVs.

## Plant vegetation

Select a cooked plant in Assets and open **Landscape → Vegetation scatter**. Set the XZ area, seed, candidate count and scale range. **Create vegetation layer** makes a single node for the area. In **Inspector → Vegetation density**, paint the mask or use **Import PNG** (up to 1024 × 1024), then **Apply layer**. Black rejects candidates, white accepts them, and gray selects a fraction. The mask's right and bottom edges point along local +X and +Z.

A layer accepts up to 100,000 candidates. Editing its mask with the same seed preserves the transforms of retained plants. Overlap layers to mix species. Choose **Individual objects** for trees that need their own collision or logic. [Vegetation Studio](https://github.com/nan-engine/nane-vegetation)
