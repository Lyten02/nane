# Engine modules and the game SDK

A native game module links against `nane::engine` through `cmake/NaneEngineSdk.cmake`. Set `NANE_ENGINE_ROOT` to the engine directory when configuring an external game. Match the configuration of the host and SDK. Debug uses `nane_engined.dll` and its matching import library. Release uses `nane_engine.dll`. Rebuild the game module after changing SDK headers or the ABI.

Each `NANE_MODULE_<NAME>` CMake option accepts `builtin`, `OFF`, or a directory that provides its own CMake implementation. Dependent targets require their declared services.

| Service | Supplies | Requires |
| --- | --- | --- |
| CONTENT | Cooked assets, textures, skeletons | Core |
| SCENE | Documents, hierarchy, projects, visibility and metrics | Content |
| PHYSICS | Collision, characters, physics world and runtime transforms | Scene |
| AUDIO_CONTENT | Audio formats, decoding and spatial calculations | Core |
| AUDIO | Mixer, voices, streams and output device | Audio content |
| GAMEPLAY | Simulation, input, UI, navigation and game DLLs | Physics and audio content |
| AUTHORING | Editing, import, publication and shipping | Gameplay |

With audio output disabled, hosts can still read audio assets. To build a simulation-only host, enable gameplay and set `NANE_RENDER_PROVIDER=OFF`. Run `nane_headless.exe --project <game> --ticks 120` to advance it by 120 fixed steps of 1/60 second.

## Rendering and extensions

`NANE_RENDER_PROVIDER` accepts `vulkan`, `OFF`, or the path to a provider's CMake directory. A graphical provider supplies `nane::render` and `nane_runtime_assets`. A provider with editor integration also supplies `nane::render_gui`. The runtime manifest lists files and DLLs to include when bundling or shipping a game.

Pass a semicolon-separated list of directories in `NANE_FRAME_PLUGINS` to register frame extensions. The host calls `before_update(float seconds)` before simulation and `after_render(const nane::PluginFrame&)` after a render attempt. Use `submitted` and `editor_preview` to interpret the latter. A headless host has no renderer or audio output. The [weather audio plugin](../plugins/weather_audio) demonstrates the interface.

```cmake
add_library(my_effect INTERFACE)
target_include_directories(my_effect INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(my_effect INTERFACE nane::engine nane::render)
nane_register_frame_plugin(my_effect my_effect.hpp MyEffect)
```


CMake keeps pinned sources in `.tools/deps`. Use `NANE_DEPENDENCY_CACHE` to choose a different cache directory. Each configuration has a separate build tree. `scripts\configure_windows.cmd Debug --compact` keeps PDBs and disables incremental linking.

## Windows tools SDK

Download the matching tools SDK from [engine releases](https://github.com/nan-engine/nane/releases) and extract it to `%LOCALAPPDATA%\nane\SDK\windows-release`, or build the Release engine and export its headers, MSVC libraries and private Vulkan runtime.

```bat
cmake --install build/windows-release --component NaneTools --prefix "%LOCALAPPDATA%\nane\SDK\windows-release"
```

Build each external application from its own repository with `scripts\build_windows.cmd`. The script uses this SDK by default. To use a relocated SDK, set `NaneTools_DIR` to its `cmake` subdirectory. The exported SDK can be copied to a separate build machine. The app carries its own runtime after compilation.
