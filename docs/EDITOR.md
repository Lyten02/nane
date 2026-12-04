# Scene editor

Open a project from Nain Launcher, or run `scripts\run_editor_windows.cmd --project <game-directory>`. The editor and game load the startup scene and its assets from the same project. Save with **Ctrl+S**, open a scene with **Ctrl+O**, and undo or redo with **Ctrl+Z** and **Ctrl+Y**.

## Scene and Play controls

| Action | Control |
| --- | --- |
| Fly around Scene View | Hold the right mouse button and use WASD. E/Q move vertically. Shift accelerates. |
| Select and frame an object | Click the object or its Hierarchy entry, then press F. |
| Move, rotate or scale | W, E or R. Choose World or Local space. Hold Ctrl for temporary snapping. |
| Duplicate or delete | Ctrl+D duplicates the subtree. Delete removes the selection. |
| Test the scene | F5 enters Play. Pause freezes simulation. Stop restores the authoring snapshot and editor camera. |
| Release or capture the pointer in Play | Esc releases the cursor. Click the viewport to resume camera input. |
| Open a separate game window | Press F6 during Play. |
| Test game movement | WASD moves, Shift runs and Space jumps. The game module may supply its own controls. |

The Inspector edits the selected node's transform, render and gameplay components. Use **Animation & Gameplay** for animator state, variables, events and save slots. Use **Assets** for model and material manifests, prefabs, textures and audio. Preview an audio asset through the UI bus. Use **UI & Localization** to edit project UI data.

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
