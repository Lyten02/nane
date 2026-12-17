# Controlling nane over MCP

The runtime, editor and studios can run as local MCP child processes. Start the executable with `--mcp-stdio`. Send UTF-8 JSON-RPC over stdin, one message per line. Read responses from stdout and diagnostics from stderr. Initialize using protocol version `2025-11-25`, send `notifications/initialized`, then call `tools/list` for the exact names and argument schemas exposed by that host. Tool results include structured data. A screenshot also returns PNG image content.

```json
{
  "mcpServers": {
    "nane": {
      "command": "C:\\GDF\\nane\\build\\windows-release\\bin\\nane.exe",
      "args": ["--mcp-stdio", "--no-audio"]
    }
  }
}
```

With [Team](TEAM.md) enabled, `team.open` opens project records in the editor or the annotation panel in a development game. For offline inspection from a UID, use `nane_board --get UID`.

Use `--project <game-directory>` to load a game. For editing, replace the executable with `nane_editor.exe`. MCP input stays inside the engine. For unattended playtests, use a private desktop so the operator keeps control of the interactive desktop.

On Linux, use `build/linux-release/bin/nane` and `nane_editor` without the `.exe` suffix. The shared editor listens on the Unix socket `$XDG_RUNTIME_DIR/nane-editor-agents-<pid>`. Run `scripts/editor_agents_mcp.py` with the same `XDG_RUNTIME_DIR`. The `--playtest` adapter is Windows-only.

## Project plugins

On Windows, start `nane_launcher.exe --plugins-mcp <project-directory>` for headless management or
`nane_editor.exe --mcp-stdio --project <project-directory>` for the current editor project.
Call `project.plugins` with one argument object per operation. The launcher uses the active engine.
The editor also accepts `{"action":"open"}` to display the panel.

| Arguments | Effect |
| --- | --- |
| `{"action":"list"}` | Return the engine, registry, standard overrides, effective packages and active order for the next start |
| `{"action":"disable-standard"}` | Disable all engine-supplied services for this project |
| `{"action":"enable-standard"}` | Restore the engine defaults while keeping project pins |
| `{"action":"enable","id":"storm"}` | Enable standard Storm and its standard dependencies |
| `{"action":"versions","id":"hello"}` | List stable Git tags. A custom HTTPS `url` can replace the registry ID |
| `{"action":"import","directory":"C:\\Downloads\\plugins","id":"rain"}` | Import DLLs and dependencies from an extracted ZIP. Omit id for all packages. New entries start disabled |
| `{"action":"add","url":"https://github.com/nan-engine/nane-plugin-hello","version":"1.1.0"}` | Resolve a disabled package and its dependencies |
| `{"action":"update","id":"hello"}` | Select latest stable or set `version` to a specific tag or `branch:main` |
| `{"action":"pull","id":"hello"}` | Refresh the tracked ref |
| `{"action":"restore"}` | Fetch missing sources at locked commits |
| `{"action":"build","id":"hello","trust":true}` | Build the dependency graph. Use `rebuild` to clean first |
| `{"action":"enable","id":"hello","trust":true}` | Enable the verified build and its dependencies for next launch |
| `{"action":"disable","id":"hello"}` | Disable without uninstalling |
| `{"action":"remove","id":"hello"}` | Remove a direct package and unreferenced dependencies |

Engine entries have `standard:true` and use the installed DLLs.
Review all external source URLs and commits before setting `trust`. Native plugins and CMake execute with the
user's permissions. See [Project plugins](PROJECT_PLUGINS.md) for version and lifecycle rules.

## Runtime

| Task | Tools or arguments |
| --- | --- |
| Query support and performance | `debug.get_capabilities`, `debug.get_state`, `debug.get_metrics`, `debug.reset_metrics` |
| Move the camera | `input.key` with `{"key":"w","action":"down"}`, `input.mouse_move` with `{"delta_x":120,"delta_y":-25}`, then `input.key` with `action:"up"` |
| Release input | `input.release_all` clears held controls. Escape releases mouse capture. |
| Change rendering | The `render` tools control mode, instance count, workload, presentation, shadows, exposure, AA and motion blur. Inspect state for the actual mode. |
| Control lighting and weather | `lighting.set`, `weather.get`, `weather.set` and `weather.simulate` |
| Capture and close | `capture.screenshot`, then `engine.quit` |

## Editor

To profile the live viewport, warm up the scene, call `debug.reset_metrics`, then sample `debug.get_metrics` after the interval you want to measure. The result includes average FPS, 1% low, CPU waits and GPU pass timings for the editor frame.

Start `nane_editor.exe --project <game-directory> --mcp-stdio`. Read the document with `editor.scene.list_nodes`, `get_node` or `find_by_uuid` under the same prefix. Lists support offset/limit pagination (maximum 1,000). Node handles carry an index and generation. Reacquire them after deletion, undo and redo. Use persistent UUIDs when names are ambiguous.

Use `window.set_fullscreen` with `{"enabled":true}` for fullscreen Scene View or `{"enabled":false}` to restore the workspace. Wait for `editor.get_state` to report the requested `fullscreen` value before capturing the new view.

Use `editor.selection.set` and `editor.camera.focus_selection` to frame a node. Pass `"extend": true` with an ID to toggle group membership as with Shift-click. Both `editor.get_state` and the selection response report the active `selection` and `selection_count`. Pass `"id": null` to clear the group. Transform a node with `editor.scene.update_node` and its `translation`, `rotation_degrees` and `scale` fields. `duplicate_node` duplicates the selected subtree in a single undoable operation. `editor.history.undo` and `editor.history.redo` act on document transactions. Call `editor.scene.save` to write changes to the canonical scene.

To click a visible surface, call `editor.selection.set` with `{"viewport_x":0.5,"viewport_y":0.5}` for the center of Scene View. Coordinates run from 0 to 1, starting at the top left of the scene image. Omit `id` and ray arguments. The response includes the visible `hit` (null on background), the resulting selection and an optional scatter `placement`. With `"extend":true`, clicking a selected node removes it from the group.

- **Assets and landscape.** `editor.assets.import` queues an import. Read `editor.get_state` for its status. `editor.landscape.scatter_model` accepts a cooked manifest, count, seed, center, size and scale range. With `procedural:true` it creates a vegetation layer with up to 100,000 candidates and an optional project-relative PNG density mask. `editor.white_box.place` returns the root of a placed block assembly.
- **Components.** The scene tools set or remove colliders, rigid bodies, audio sources/listeners, reverb, animators and gameplay components. `editor.audio.preview` auditions audio. `editor.animation.preview` can play, pause, scrub and stop in Edit mode.
- **Play and saves.** `editor.gameplay.save_or_load` accepts start/stop Play and save/load actions. Save slots are sandboxed under the project. Studio-specific MCP profiles are documented in [Character Studio](https://github.com/nan-engine/nane-character) and [Vegetation Studio](https://github.com/nan-engine/nane-vegetation).

In 0.1.9 the editor reports the effective Weather panel state in `weather.get` as
`editor_panel_open`. Inspect `providers` for the active services. `editor.weather.preview`
requires Weather. `weather.simulate` requires Weather, Clouds and Storm.

## Inspect a saved scene without launching the editor

Start a read-only server with Windows Python 3.10 or later.

```bat
python -B scripts\scene_spatial_mcp.py --projects-root C:\GDF\projects
```

| Tool | Result |
| --- | --- |
| `level.nodes` | Search name, UUID and asset path. Results are paged, with sublevel references. |
| `level.bounds` | LOD0 world bounds including parent transforms, triangle count and declared collider. |
| `level.contacts` | Bounds and triangle contacts, material information and coplanar overlap vs edge contact. A bounded search can return `complete:false`. |
| `level.support` | Floor/support gap sampled beneath the object, including a 3 × 3 grid and footprint extremes. Inspect sample coordinates for narrow legs. |

By default the server reads the startup scene. Pass `scene` to choose another project-relative scene or sublevel. Results describe saved geometry in its authored pose. Animation, gameplay displacement, simplified colliders and alpha masks can change the visible or simulated result. One closed solid entirely inside another can have no intersecting surface triangles.

## Share one editor

1. In **Window → Participants**, choose **Share this editor**, or start `nane_editor.exe --project <game> --agent-host`. The panel displays the editor PID and current reservations. **Take over** frees an area for the operator. **Stop sharing** ends the sessions.
2. Configure a separate stdio child for each participant with `python -B scripts\editor_agents_mcp.py --name Lighting`. Choose distinct names and add `--editor-pid <pid>` when multiple editors are open.
3. Call `agent.nodes`, select a UUID and use `agent.claim`. Add `subtree:true` to include children. Read the claimed nodes again and submit the returned `ticket` and an `operations` array to `agent.commit`. A successful batch produces one undo record and a new ticket. On a lost response, inspect the journal before retrying.
4. Create a separate root with `agent.create_branch`. In a reserved branch you can create folders, cubes and point/spot lights, edit transforms and visibility, or reparent and delete descendants. Release with `agent.release`. The operator saves the canonical scene with **Ctrl+S**.

Use `agent.status` with the last cursor as `after`. Refresh via `agent.nodes` when `history_gap` is true. Requests renew the session (90 s by default). Use `agent.reconnect` after a drop. Each editor supports eight participants, one reservation of up to 256 nodes per participant, 64 operations per batch and 128 journal events.

For a private playtest, start another adapter with its own name and `--playtest`. It stages the current scene, project assets and game module in a temporary project, starts the game muted on its own Windows desktop, and exposes runtime MCP. Quit through `engine.quit` or close the adapter's stdin to clean up.
