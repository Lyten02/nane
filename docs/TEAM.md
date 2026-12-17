# Team board, notes and Canvas

Team is a [standard Windows plugin](PROJECT_PLUGINS.md) for the Vulkan editor and development game.
Select a project in Launcher and choose **Team board** to work without starting the game or editor.
All three windows use the same project directory. The first save creates `team/`.

## From a bug to QA

1. Select an object in the editor and press **F2** or use **Add note** in the hierarchy. For a file,
   right-click it in **Assets** and choose **Add asset note**. The inspector's **Notes** opens a filtered
   list. Clear **Selection only** or use **Team → Notes** for the whole project.
2. In a development game started against a project, press **F2** to pause gameplay, then click an object.
   **Move left** and **Move right** reveal objects hidden behind the panel. **F2** resumes the game.
   The plugin uses pixel picking where supported and falls back to bounds on unsupported devices.
3. Type a description. **Ctrl+V** or **Paste image** attaches a PNG or bitmap from the Windows clipboard.
   The editor saves after a short pause. **Save** writes immediately. **Copy UID** and **Copy for agent**
   also save first. The latter includes project and record paths, text, related files and image paths.
4. Choose **+ Linked task** on a note or Canvas. Team copies its title, text and assignee into a new card.
   The original keeps its UID and snapshot. Open the source from the card, or use **Open on board** next
   to the current status on the original. Multiple tasks can refer to one source.
5. Open **Team → Task board** or press **Shift+F2** in the editor. Drag a card between columns or
   change its **Status**. Use **+ Column**, **Edit** and the arrow buttons to describe, rename and
   reorder columns. Search includes titles, descriptions, assignees and UIDs. **Refresh** reads edits
   from the CLI or another window. Use the board in Launcher for the same workflow.

A note records the scene, editor or game mode, camera basis, pose and field of view. Object picks add
the node UUID, placement, asset, local transform, material and available bounds or runtime origin.
The snapshot includes engine build, GPU, driver, output and rendering sizes, requested and effective AA,
lighting, shadows, GI, weather, visibility, LOD and post-processing settings. In the original scene,
**Restore view & select** returns to the camera and object. Recorded render settings are diagnostic data.
Restoring the camera leaves the project's current render settings in place.

## Sketch a scene

In **Assets**, right-click a folder or empty space inside the current folder, choose **Create Canvas**,
enter a name and press Enter. Drag the resulting `.nanecanvas` file into **Scene View**. The drop
uses the collision surface under the cursor, the ground plane in an empty view, or a point ten units
along the ray if it misses both. **Add to Scene** places it at the center of the view.

Each Canvas has one editable placement. Click its marker or its entry under **Scene Hierarchy → Canvases**
to open it. Double-clicking the file works too. Drag the file or hierarchy row again to move it and
record the new camera. The drawing and UID stay the same. Right-click the marker or hierarchy entry
and choose **Remove from scene** to keep the asset for later. **Team → Show Canvas markers** toggles
the overlay. Placements are stored with Team and do not introduce runtime scene objects.

**Team → New Canvas from view** creates an already placed asset in the current folder.
With a selection the starting anchor uses
the object's bounds when available. Otherwise it uses the central viewing ray. Adjust **World anchor**
or Alt-click the Canvas to intersect the saved camera ray with the horizontal plane at the anchor's Y.
Choose **Use current view** to replace the saved camera while keeping the anchor. **Restore view**
returns to that camera in the recorded scene. The editor shows the live scene behind the sketch when
the camera matches. Use **Details** to name the sketch and add instructions.

Draw with **Pen** or **Line**, choose color and thickness, and use **Undo** for the last stroke.
**Ctrl+V** attaches an image and makes it the background. Select another attached image or use
**Hide background**. The generated PNG combines the strokes with the selected background or a plain
backdrop. Paste a scene screenshot when the agent needs the exact frame in the exported image.
Reopen sketches in **Assets → Canvas assets** or the **Canvases** tab. These are development assets
in the project, independent of the cooked scene.

## Delete a note or Canvas

Right-click a row in **Notes** or **Canvases**, choose **Delete note** or **Delete Canvas** and
confirm. Canvas deletion is also available on the file, scene marker and hierarchy entry.
The confirmation removes the record, its placement, asset handle, sketch and unused attachments.
Other records keep their shared images. Linked tasks keep their copied text and show the missing source
UID. Use **Remove from scene** to keep a Canvas with its sketches and attachments.

## Give an agent a UID

Run `nane_board.exe` from the matching engine's `bin` directory. The commands below use PowerShell.
Replace `$uid` with the copied 32-character lowercase hexadecimal ID.

```powershell
$uid = '<uid>'
$entry = .\nane_board.exe --get $uid | ConvertFrom-Json
$entry.record
$entry.links
$entry.screenshots
$entry.sketch
```

Lookup searches the Launcher project registry. It respects `NANE_PROJECT_REGISTRY` and
`NANE_LAUNCHER_HOME`. For unregistered projects, custom registries or duplicate checkouts, use
`--project DIR --get UID`. Commands return UTF-8 JSON without opening a window or loading game code.
Use the returned column IDs for status changes.

```powershell
$project = $entry.project
.\nane_board.exe --project $project --list
$task = .\nane_board.exe --project $project --promote $uid doing | ConvertFrom-Json
.\nane_board.exe --project $project --assign $task.record.id Codex
.\nane_board.exe --project $project --move $task.record.id qa
.\nane_board.exe --project $project --add-column "Art review" "Check the shot with the art director"
.\nane_board.exe --project $project --task "Check lighting" todo
```

Use `--promote` for a note or Canvas only when a new card is needed. Inspect `links` first to reuse an
existing task. Open screenshots and the sketch as images. For a live [MCP](MCP.md) session, call
`team.open` with an `action` from this table.

| Host | Actions | Extra fields |
| --- | --- | --- |
| Editor | `board`, `notes`, `record` | Supply `uid` for `record`. |
| Editor | `annotate`, `canvas` | Optional `text` saves a new record from the selection and view. |
| Development game | `open`, `pick`, `close` | `pick` takes normalized `viewport_x` and `viewport_y` from top left and optional `text`. Picking completes asynchronously. |

## Sharing and storage

Share the project's `team/` directory and its `.nanecanvas` assets through version control or accessible storage. Copying a UID or a
handoff writes the clipboard locally. The agent needs access to the files. Team performs no upload,
account sign-in or background synchronization.

| Project path | Format |
| --- | --- |
| `assets/<folder>/<name>.nanecanvas` | JSON handle to the Canvas UID. The record stores the asset path, scene, placement flag, anchor and camera. |
| `team/<uid>.json` | One UTF-8 record, format 1. Types are `note`, `task` and `canvas`. A task's `source` points to its original. Both directions are resolved on read. |
| `team/board.json` | Custom columns with stable IDs, names and descriptions. Defaults are `todo`, `doing`, `qa`, `done`. |
| `team/images/<image-uid>.png` | Clipboard attachments referenced by filename in `images`. |
| `team/<canvas-uid>.png` | Derived sketch preview. The JSON stores normalized stroke points from top left, packed RGBA colors, widths and the world anchor. |

Writes use a temporary file and a short project lock. If another process changed a record, preserve
the draft with **Save as new copy** or use **Discard & reload**. The board reads up to 10,000 records
and 64 MiB of record JSON, with a 4 MiB limit per record. It reports skipped records. Each item supports
32 images up to 16 megapixels and 8192 pixels per side. A Canvas supports 32,768 points.

Disable **Team** under **Project plugins** and reopen the project. Existing data stays on disk. An older
project with a pinned selection may need Team enabled explicitly. The build option is `NANE_PLUGIN_TEAM`.
Ship and Bundle Runtime exclude the development DLL, board and records.
