# nane

**nane (not an engine)** is a native game engine for Windows x64 and Linux x86-64 with a Vulkan 1.3 renderer, a scene editor and a C++ game SDK.

## Start a project

Open [nane Launcher](https://github.com/nan-engine/nane-launcher) to install an engine version or create a game. Open the project in the editor, press **F5** to play and save the scene with **Ctrl+S**.

In launcher 0.1.2 or later, choose **Engines and studios → Prebuilt release → Refresh releases**, select a version and click **Download and use**. The same Windows x64 and Linux x86-64 ZIPs are available from [GitHub Releases](https://github.com/nan-engine/nane/releases). Extract the complete ZIP and start the editor from `bin`. The editor and runtime require a Vulkan 1.3 driver.

On Windows, opening `nane_editor.exe` or `nane.exe` directly starts a desktop application without a new terminal. Start them from nane Launcher to see their logs in **Output**. Shell commands and agents can still use the same executables with redirected standard streams. With `--mcp-stdio`, stdout carries JSON-RPC and stderr carries diagnostics.

The Linux x86-64 ZIP also includes `bin/nane_headless`. It runs a project's simulation without a display, audio output or Vulkan driver. The following command advances the project by 120 fixed steps of 1/60 second and exits.

```sh
./bin/nane_headless --project /path/to/my_game --ticks 120
```

Keep `libnane_engine.so` beside the executable. Projects with native game code need a Linux game module built against the matching SDK.

The Windows x64 engine ships with ten [standard plugins](docs/PROJECT_PLUGINS.md#standard-plugins).
New projects start with Jolt, Weather, Clouds, Rain, Snow, Storm, Vegetation, Scatter, Landscape and [Team](docs/TEAM.md) enabled.
Use **File → Project plugins** to disable individual services or the full set. Reopen the project to apply changes.
For a source build without them, set `NANE_STANDARD_PLUGINS=OFF`.

For a source installation, use Windows x64, Visual Studio 2022 with Desktop development with C++, CMake and a Vulkan 1.3-capable driver. The configure script locates MSVC and Ninja. It downloads missing pinned build dependencies when needed. Install the Vulkan SDK to compile and validate shaders.

```bat
scripts\configure_windows.cmd Release
scripts\build_windows.cmd Release
```

The build script runs the native unit tests. The Release programs are in `build\windows-release\bin`. To work with a game directly, pass its directory to the editor or runtime.

```bat
scripts\run_editor_windows.cmd --project ..\projects\my_game
scripts\run_windows.cmd --project ..\projects\my_game
```

On Linux x86-64, use GCC with C++23 support, CMake 3.22 or newer, Ninja, `tar` or `bsdtar` and a Vulkan 1.3 driver with a Wayland or X11 session. The first configure downloads the pinned dependencies, including SDL3. Its X11 and Wayland backends need the corresponding development headers. Shaders are prebuilt in `shaders/spv`, so the Vulkan SDK is optional.

```sh
scripts/build_linux.sh
build/linux-release/bin/nane_editor --project ../projects/my_game
```

The script configures `build/linux-release` once, builds it and runs the tests. The renderer test needs a graphical session. Executables have no `.exe` suffix. They find `libnane_engine.so` and `libSDL3.so.0` beside themselves. Game modules build as `bin/<name>_game.so`. The manifest keeps its Windows names, for example `bin/<name>_game.dll` and `<name>.exe`, and Linux maps them. To use the build from nane Launcher, choose **Attach local bin** with `build/linux-release/bin`, or run `nane-launcher --catalog-attach nane <bin-directory>`. Linux supports Release builds only. FSR 3, icons embedded in executables and the `--playtest` agent adapter are Windows-only.

To deliver a game, select **Ship** in nane Launcher and choose a new output directory. The equivalent command is `nane_launcher.exe --ship <project-directory> --output <new-directory>`. **Build Game** prepares a project for local game-module development. **Ship** produces a standalone game for distribution.

### Windows development builds

Build Game binds the project's small EXE to the selected Release `bin` in
`.nane/engine-bin.txt`. The game module links against the SDK import library.
Rebuilding the Release at that path updates both the engine and renderer on the next
launch, without copying runtime DLLs or shaders to any working project. Keep this
machine-specific path out of source control. To pin a compatible local core, place
`nane_engine.dll` in the project root. Remove it to use the selected Release again.
Only Ship stages the full runtime in a separate standalone output folder.

## Guides

| Task | Guide |
| --- | --- |
| Edit a scene, import assets and generate terrain | [Scene editor](docs/EDITOR.md) |
| Set up the camera, lighting, atmosphere, water and effects | [Rendering and environment](docs/ENVIRONMENT.md) |
| Create and publish a character | [Character Studio](https://github.com/nan-engine/nane-character) |
| Generate vegetation, paint foliage and cook LODs | [Vegetation Studio](https://github.com/nan-engine/nane-vegetation) |
| Export from Blender and validate content | [Content pipeline](docs/CONTENT_PIPELINE_CONTRACT.md) |
| Manage project plugins on Windows | [Project plugins](docs/PROJECT_PLUGINS.md) · [MCP](docs/MCP.md#project-plugins) |
| Write a game module or configure engine services | [Gameplay SDK](docs/ENGINE_GAMEPLAY_API.md) · [Modules](docs/ENGINE_MODULES.md) |
| Author materials, emissive surfaces, streams and LOD transitions | [Materials](docs/MATERIALS.md) · [Emission](docs/MATERIAL_EMISSION.md) · [Geometry LOD](docs/GEOMETRY_LOD.md) |
| Read a Team UID, annotate an object or track a task | [Team board, notes and Canvas](docs/TEAM.md) |
| Inspect or control an editor or game from an agent | [MCP](docs/MCP.md) · [Agent contract](AGENTS.md) |
| Find the application icons and proposed interface colors | [Brand assets](branding/README.md) |

External games created with an earlier SDK need their project manifests, asset references and C++ module updated for the nane names. Keep a separate copy of such a game when porting. New projects use `project.naneproject.json`, the `nane::` namespace and `NaneEngineSdk.cmake`.
