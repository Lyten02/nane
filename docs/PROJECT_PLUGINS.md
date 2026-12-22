# Project plugins on Windows x64

## Standard plugins

New projects use all available engine plugins. No import, network access or project-local build
is needed. Select **File → Project plugins** in the editor or **Plugins...** in a matching Launcher.
Choose **Disable all** under **Standard plugins** for a minimal project, or select individual entries.
Reopen the project after changes. Run **Bundle Runtime** again to bring back DLLs omitted from
an earlier standalone copy. Ship always uses the selected Release engine.

| Standard service | Requires | CMake option |
| --- | --- | --- |
| [Jolt physics and hair](../plugins/jolt) | — | `NANE_PLUGIN_JOLT` |
| [Weather](../plugins/weather) | — | `NANE_PLUGIN_WEATHER` |
| [Clouds](../plugins/clouds) | Weather | `NANE_PLUGIN_CLOUDS` |
| [Rain](../plugins/rain) | Weather | `NANE_PLUGIN_RAIN` |
| [Snow](../plugins/snow) | Weather | `NANE_PLUGIN_SNOW` |
| [Storm](../plugins/storm) | Clouds | `NANE_PLUGIN_STORM` |
| [Vegetation](../plugins/vegetation) | — | `NANE_PLUGIN_VEGETATION` |
| [Scatter](../plugins/scatter) | Vegetation | `NANE_PLUGIN_SCATTER` |
| [Landscape](../plugins/landscape) | — | `NANE_PLUGIN_LANDSCAPE` |
| [Team board, notes and Canvas](TEAM.md) | Windows Vulkan GUI | `NANE_PLUGIN_TEAM` |

Team is a development plugin. Bundle Runtime and Ship omit its DLL and project data.

Disabling Weather stops all four dependent channels. Enabling Storm restores its standard
dependencies. Individual choices such as a disabled Rain persist through a Weather toggle.
**Enable all** resets the standard selection. Neither bulk operation changes external packages.
See [what remains available](ENGINE_MODULES.md#project-services) with each service absent.

The engine reads `bin/plugins/standard.json` and verifies SHA-256, engine compatibility and
the exported plugin contract before starting each service. Missing DLLs and their dependent
standard plugins are skipped. A present DLL with a mismatched hash is an error.
Close the hosts and remove `bin/plugins/<id>` to uninstall a provider, or remove
`bin/plugins` to uninstall all standard providers. This affects every project using that installation.

For a source build, remove any of the source directories listed above or set its option
to `OFF`. The renderer, frame plugins and White Box use separate build options.
The following commands disable the entire standard set in a configured Release tree.

```bat
cmake -S . -B build/windows-release -DNANE_STANDARD_PLUGINS=OFF
scripts\build_windows.cmd Release
```

Set the option back to `ON` to restore the available providers. Build selection controls the catalog
and the DLLs installed in a fresh Engine or NaneTools package. Jolt is fetched only for its DLL.
Use a fresh installation directory to exclude stale files from earlier builds.

### Project selection and migration

The first change creates or updates `nane.plugins.json`. This selection keeps Weather and Rain
and turns off every other standard service.

```json
{"format":1,"packages":{},"standard":{"*":false,"weather":true,"rain":true}}
```

A missing `*` defaults to true. A nonempty legacy lock with no `standard` field preserves the
old explicit selection until you enable standard services. Existing pins take precedence over
engine copies, including disabled pins. Standard services never enable a disabled external DLL.
To migrate a pinned plugin, remove its dependent packages and the project package first,
then enable its standard entry. A project can still replace a service with a different provider.

Bundle Runtime and Ship copy active standard services to `engine/plugins` beside the bundled
renderer assets. The game uses this private catalog. Ship also copies the active external graph
to `.nane/plugins/bin`. Both sets run independently of the engine installation.

## External plugins

The editor uses the Launcher's registry after its first launch. Select an engine with
`bin/nane-plugin-host.json` and `bin/nane_plugin.h`. Hello remains an external example.

## Install prebuilt DLLs

1. Download the [Windows x64 bundle or an individual release](https://github.com/nan-engine/nane-plugins).
   Each ZIP includes its dependencies. Extract it to a separate directory, keeping `.nane` and `nane.plugins.json` together.
2. Select **+ Add plugin → Prebuilt DLLs**, enter the extracted folder and click **Import package**.
   The manager checks engine constraints and DLL hashes before updating the project lock. These checks
   detect file mismatches. Verify the origin of the archive before trusting native code.
3. **Enable** only the features you need. Dependencies activate automatically. Reopen the project.
   Ship copies just the active graph. The running host holds the old DLLs until restart.

For example, install only Rain and its dependency from the full bundle, then enable Rain after review.

```bat
nane_launcher.exe --plugins "C:\Games\MyProject" import --directory "C:\Downloads\plugins" --id rain
nane_launcher.exe --plugins "C:\Games\MyProject" enable --id rain --trust
```

Omit `--id` during import to install the entire archive. New entries start disabled.

## Editor tools

The editor uses the services that actually started for this project. Weather appears in Window,
Renderer and the ocean inspector only when the Weather service is available. A saved open panel
or preview preference is ignored while the service is absent and restored when it returns.
The controls for Clouds, Storm, Rain and Snow follow the loaded channels. Wind remains editable
with precipitation alone. A fixed sun hour is available in Renderer without Weather.

Without Landscape, the terrain panel offers heightmap import. Without Scatter, individual model
placement remains available and procedural placement controls are hidden. Saved layers are retained.
Reopen the project after changing the active plugins. If a DLL fails validation, check Project plugins
for the startup error.

## Install from source

1. Click **+ Add plugin**. Pick **Hello** or paste an HTTPS Git URL.
2. Click **Find versions** to list stable tags, newest first. Leave the version blank for the latest stable
   release, enter `1.1.0` or `v1.1.0` to pin a tag, or enter `branch:main` to follow a branch.
3. **Add plugin** downloads source and resolves dependencies. Review each repository and commit.
4. Click **Build** and then **Enable**. Only trust code you have reviewed. CMake scripts and DLLs run
   with your Windows permissions. Installing a package does not build or activate it.
5. Reopen the project or start the game. **Disable** keeps the installation. **Remove** also drops
   dependencies no longer referenced by the project.

**Pull** follows a selected branch or verifies a pinned tag. A moved tag is rejected.
**Update to latest** selects the newest stable tag. Enter a specific version to upgrade or downgrade.
A changed commit invalidates its build and dependent builds. Build and enable again.
**Rebuild** runs a clean build of the selected plugin and its dependencies.
The running editor keeps its current DLLs until restart. If startup fails, it opens the plugin panel
with a diagnostic and rolls back the plugins it already started.

## Repositories and versions

Use the [Hello repository](https://github.com/nan-engine/nane-plugin-hello) as a working example.
Each repository has a root `CMakeLists.txt` and `nane.plugin.json`. An example that depends on Hello follows.

```json
{
  "id": "example",
  "version": "1.2.0",
  "engine": ">=0.1.5 <0.2.0",
  "dependencies": [
    {
      "id": "hello",
      "url": "https://github.com/nan-engine/nane-plugin-hello",
      "version": "1.1.0"
    }
  ]
}
```

- IDs start with a lowercase ASCII letter and contain up to 64 lowercase letters, digits, underscores or hyphens.
- Use numeric `major.minor.patch` versions. Stable tags must match the manifest, with an optional leading `v`.
- `engine` accepts an exact version like `0.1.5`, a space-separated conjunction of `=`, `<`, `<=`, `>` or `>=`
  comparisons, or `*` (also the default if omitted). Checks use the selected engine in Launcher,
  the current host in the editor and runtime, and the Release engine during Ship.
- Plugin dependencies use exact versions and explicit URLs. The resolver installs a single version per ID,
  shares common dependencies, checks the entire graph for cycles and rejects conflicting sources or pins.
  At most 128 packages may be installed. Dependencies build and start before consumers and stop in reverse order.
  A dependency stays active while any enabled consumer needs it. Disable those consumers first.
- Use HTTPS repositories accessible through noninteractive Git. Keep tokens out of URLs.
  Git, CMake 3.22+ and Visual Studio 2022 Desktop development with C++ are required for the source workflow.

## Native interface

Build a CMake shared library target named `nane_plugin` producing `Release/nane_plugin.dll`.
The manager sets `NANE_PLUGIN_SDK` (directory containing [nane_plugin.h](../src/nane_plugin.h)),
`NANE_ENGINE_VERSION`, and `NANE_DEP_<id>_DIR` and `NANE_DEP_<id>_DLL` for each direct dependency.
Use the dependency directory for shared headers. The host manages dependency lifetimes. Each
plugin must be self-contained apart from the host and system libraries. Additional runtime files
and arbitrary DLL import chains are not packaged.

For a legacy frame extension, export `nane_plugin_v1` and return a static `NanePluginV1` whose ID and version match the manifest.
The host verifies DLL SHA-256 and the exported contract. Callbacks are optional and must never throw.
The host and frame services are borrowed from successful start through stop. The C header works without
linking the engine. Access to native C++ frame services requires a matching SDK, build configuration and ABI.
Frame callbacks follow the [frame extension contract](ENGINE_MODULES.md#rendering-and-extensions).
Avoid per-frame logging, allocations and filesystem access.

## Service providers and extensions

Use [nane_services.h](../src/nane_services.h) and define `NANE_PLUGIN_IMPLEMENTATION` in one
translation unit. Export `nane_plugin_v2` with a static descriptor matching the manifest. Each
service has a name, interface version, byte size and immutable function table. The host prefers
v2, rejects duplicate name/version pairs and publishes the tables only after successful startup.
A plugin may expose up to 64 tables. A failed `start` must release its own partial state.
Previously started plugins receive `stop` in reverse dependency order.

Use `nane_service<T>(host->services, name, version)` to request a compatible table or `nullptr`.
Declare a dependency on each plugin whose services you retain. During startup only earlier providers
are visible. Use `services.at(services.context, index)` until null for discovery after startup.
All observers expire on unload. Release instances through their creating DLL before then.
Keep callbacks exception-free, respect the calling thread and avoid per-frame allocations and I/O.
Generation callbacks can run on an import worker. For C++ tables such as weather, use the matching
SDK headers and ABI. The C service registry itself requires no engine import library.

### Replace physics

Publish `NanePhysicsV1` under `NANE_PHYSICS_SERVICE` from [nane_physics.h](../src/nane_physics.h).
Implement worlds, boxes, balls, launch, stepping and position queries. Cloth functions are an optional
pair. Hair is a separate `NaneHairV1` service. See the [alternative provider](../tests/provider_fixture.cpp)
and [Jolt implementation](../plugins/jolt). Use a new manifest ID, disable
the existing provider and enable yours. Consumers that pin a specific package in their manifests must
update those dependencies. Game modules can use the same [wrapper](../src/physics_simulation.hpp)
with either implementation.

```cpp
bool check_world(const nane::GameModuleHostContext& host) {
    nane::PhysicsSimulation world(host.services);
    if (!world) return false;
    const auto ball = world.add_ball({0, 10, 0}, .2f, {});
    NaneVector3 position{};
    return ball != world.invalid && world.advance(1.f / 60.f) && world.position(ball, position);
}
```

#### Character clothing

The optional `add_curtain` and `cloth_vertices` functions support a rectangular grid with a pinned
top row. Character Studio currently bakes fitted garments into skinned meshes. If a game needs
cloth dynamics, see `docs/TAILORING_RUNTIME.md` in the `nane-character` repository for the proposed
per-garment controls, masks and moving attachments. Keep this extension optional so a project
can animate the same clothing with the physics provider disabled.

### Extend weather

Start from [Rain](../plugins/rain) and keep its Weather dependency.
To replace Rain, implement `WeatherChannelV1` under `nane.weather.rain` and disable the original Rain.
To add behavior alongside existing channels, give the package a unique ID such as `calm` and use
the following source with manifest version `1.0.0`. Weather discovers named modifiers once and
applies them in graph order to a copy of the target settings before blending.

```cpp
#define NANE_PLUGIN_IMPLEMENTATION
#include "nane_weather.hpp"

extern "C" const NanePluginV2* nane_plugin_v2() {
    static const nane::WeatherModifierV1 modifier{
        [](nane::WeatherSettings& settings) noexcept { settings.sea_state = 0.f; }
    };
    static const NaneService service{"nane.weather.modifier.calm", 1, sizeof(modifier), &modifier};
    static const NanePluginV2 plugin{sizeof(NanePluginV2), "calm", "1.0.0", 1, &service};
    return &plugin;
}
```

The other contracts are [weather and storm](../src/nane_weather.hpp),
[vegetation and scatter](../src/nane_vegetation.h) and [landscape](../src/nane_landscape.h).
A new shader, rendering pass or editor panel still needs a corresponding host integration.

## Project files and automation

Commit `nane.plugins.json` alongside `project.naneproject.json`. It records source URLs, refs, commits,
versions, constraints, dependencies, activation and built DLL hashes. Mutations take an exclusive
project lock and replace the JSON atomically. A failed resolution or build keeps the old lock.
The generated `.nane/plugins/` directory holds detached checkouts, CMake output and DLLs.
Use **Restore sources** after cloning a project, then review and build its plugins.
Keep source changes in your own repository. Modified checkouts are rejected and retained.
Ship includes only the active graph and verified DLLs, without source paths, Git metadata or build directories.

Use [project.plugins over MCP](MCP.md#project-plugins) for agent access. The Launcher CLI also exposes
the same operations. An example with a pinned version follows.

```bat
nane_launcher.exe --plugins "C:\Games\MyProject" add --id hello --version 1.1.0
nane_launcher.exe --plugins "C:\Games\MyProject" build --id hello --trust
nane_launcher.exe --plugins "C:\Games\MyProject" enable --id hello --trust
```
