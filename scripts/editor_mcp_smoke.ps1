param(
    [Parameter(Mandatory = $true)]
    [string]$ExePath,
    [switch]$Validation,
    [switch]$Fullscreen,
    [ValidateRange(320, 16384)]
    [int]$Width = 800,
    [ValidateRange(240, 16384)]
    [int]$Height = 600,
    [ValidateSet('forward','clustered')]
    [string]$LocalLighting = 'clustered',
    [string]$ScreenshotPath,
    [string]$MaterialPath
)

$ErrorActionPreference = "Stop"

$startInfo = New-Object System.Diagnostics.ProcessStartInfo
$startInfo.FileName = $ExePath
$validationArgument = if ($Validation) { "--validation" } else { "--no-validation" }
$startInfo.Arguments = "--mcp-stdio $validationArgument --width $Width --height $Height --local-lighting $LocalLighting"
$startInfo.UseShellExecute = $false
$startInfo.CreateNoWindow = $true
$startInfo.RedirectStandardInput = $true
$startInfo.RedirectStandardOutput = $true
$startInfo.RedirectStandardError = $true

$process = New-Object System.Diagnostics.Process
$process.StartInfo = $startInfo
if (-not $process.Start()) {
    throw "Unable to start $ExePath"
}
$stderrTask = $process.StandardError.ReadToEndAsync()
$smokePrefabFile = $null
$smokePrefabDirCreated = $false
$smokeSaveFile = $null
$smokeSaveDirCreated = $false

function Send-McpMessage {
    param(
        [Parameter(Mandatory = $true)]
        [hashtable]$Message,
        [Nullable[int]]$ExpectedId = $null
    )
    $process.StandardInput.WriteLine(
        ($Message | ConvertTo-Json -Compress -Depth 20))
    $process.StandardInput.Flush()
    if ($null -eq $ExpectedId) {
        return $null
    }
    $line = $process.StandardOutput.ReadLine()
    if ([string]::IsNullOrWhiteSpace($line)) {
        throw "MCP stdout closed before response $ExpectedId"
    }
    $response = $line | ConvertFrom-Json
    if ($response.id -ne $ExpectedId -or $null -ne $response.error) {
        throw "Unexpected MCP response: $line"
    }
    return $response.result
}

function Set-SmokeSceneFullscreen([bool]$Enabled, [int]$RequestId) {
    $request = Send-McpMessage @{
        jsonrpc = '2.0'; id = $RequestId; method = 'tools/call'
        params = @{ name = 'window.set_fullscreen'; arguments = @{ enabled = $Enabled } }
    } $RequestId
    if ($request.isError) { throw 'Fullscreen Scene View request failed' }
    for ($i = 1; $i -le 60; ++$i) {
        $state = Send-McpMessage @{
            jsonrpc = '2.0'; id = ($RequestId + $i); method = 'tools/call'
            params = @{ name = 'editor.get_state'; arguments = @{} }
        } ($RequestId + $i)
        if ($state.isError) { throw 'Unable to check fullscreen Scene View' }
        if ($state.structuredContent.fullscreen -eq $Enabled) { return $state.structuredContent }
        Start-Sleep -Milliseconds 30
    }
    throw 'Fullscreen Scene View did not reach the requested state'
}

try {
    $initialize = Send-McpMessage @{
        jsonrpc = "2.0"; id = 1; method = "initialize"
        params = @{
            protocolVersion = "2025-11-25"; capabilities = @{}
            clientInfo = @{ name = "nane-editor-smoke"; version = "1.0.0" }
        }
    } 1
    Send-McpMessage @{ jsonrpc = "2.0"; method = "notifications/initialized" }

    $toolList = Send-McpMessage @{
        jsonrpc = "2.0"; id = 2; method = "tools/list"; params = @{}
    } 2
    $toolNames = @($toolList.tools | ForEach-Object { $_.name })
    foreach ($required in @(
        "editor.get_state",
        "render.set_exposure",
        "render.set_color_grading",
        "render.set_subsurface",
        "render.set_motion_blur",
        "render.set_anti_aliasing",
        "render.set_vegetation_aa",
        "editor.scene.list_nodes",
        "editor.scene.get_node",
        "editor.scene.find_by_uuid",
        "editor.scene.create_node",
        "editor.scene.update_node",
        "editor.scene.delete_node",
        "editor.scene.reparent_node",
        "editor.scene.duplicate_node",
        "editor.scene.set_collider",
        "editor.scene.remove_collider",
        "editor.scene.set_rigid_body",
        "editor.scene.remove_rigid_body",
        "editor.scene.set_audio_source",
        "editor.scene.remove_audio_source",
        "editor.scene.set_audio_listener",
        "editor.scene.remove_audio_listener",
        "editor.scene.set_reverb_zone",
        "editor.scene.remove_reverb_zone",
        "editor.audio.set_bus",
        "editor.audio.preview",
        "editor.scene.set_animator",
        "editor.scene.remove_animator",
        "editor.animation.preview",
        "editor.scene.set_gameplay",
        "editor.scene.remove_gameplay",
        "editor.gameplay.save_or_load",
        "editor.scene.set_ui_marker",
        "editor.scene.remove_ui_marker",
        "editor.ui.configure",
        "editor.scene.set_spline",
        "editor.scene.remove_spline",
        "editor.sequencer.control",
        "editor.scene.set_nav_obstacle",
        "editor.scene.remove_nav_obstacle",
        "editor.scene.set_off_mesh_link",
        "editor.scene.remove_off_mesh_link",
        "editor.scene.set_npc_ai",
        "editor.scene.remove_npc_ai",
        "editor.navigation.control",
        "editor.prefab.save",
        "editor.prefab.instantiate",
        "editor.prefab.unpack",
        "editor.selection.set",
        "window.set_fullscreen",
        "editor.camera.focus_selection",
        "editor.landscape.create_flat_ground",
        "editor.landscape.scatter_model",
        "editor.assets.list",
        "editor.assets.import",
        "editor.material.get",
        "editor.material.set_tessellation",
        "editor.history.undo",
        "editor.history.redo",
        "editor.scene.save",
        "capture.screenshot",
        "engine.quit"
    )) {
        if ($required -notin $toolNames) {
            throw "Required editor MCP tool is missing: $required"
        }
    }

    $before = Send-McpMessage @{
        jsonrpc = "2.0"; id = 3; method = "tools/call"
        params = @{ name = "editor.get_state"; arguments = @{} }
    } 3
    if ($before.isError) { throw "Unable to read editor state" }

    if ("editor.white_box.place" -in $toolNames) {
        $stairs = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2020; method = "tools/call"
            params = @{ name = "editor.white_box.place"; arguments = @{
                shape = "stairs"; base = @(3, 1, -4); size = @(2, 1, 3); steps = 4; rotation_degrees = 90
            } }
        } 2020
        $placed = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2021; method = "tools/call"
            params = @{ name = "editor.get_state"; arguments = @{} }
        } 2021
        if ($stairs.isError -or $stairs.structuredContent.node.kind -ne "folder" -or
            $placed.structuredContent.node_count -ne $before.structuredContent.node_count + 5) {
            throw "White Box placement must create a group and four steps"
        }
        $undo = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2022; method = "tools/call"
            params = @{ name = "editor.history.undo"; arguments = @{} }
        } 2022
        $restored = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2023; method = "tools/call"
            params = @{ name = "editor.get_state"; arguments = @{} }
        } 2023
        if ($undo.isError -or $restored.structuredContent.node_count -ne $before.structuredContent.node_count) {
            throw "One undo must remove the complete White Box staircase"
        }
    }

    if (-not [string]::IsNullOrWhiteSpace($MaterialPath)) {
        $materialBefore = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2010; method = "tools/call"
            params = @{
                name = "editor.material.get"
                arguments = @{ path = $MaterialPath }
            }
        } 2010
        if ($materialBefore.isError -or
            $null -eq $materialBefore.structuredContent.material.displacement_texture) {
            throw "Unable to inspect tessellated material"
        }
        $original = $materialBefore.structuredContent.material.tessellation
        $temporaryTarget = if ([double]$original.target_edge_pixels -lt 1024.0) {
            [double]$original.target_edge_pixels + 1.0
        } else { 1023.0 }
        $materialChanged = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2011; method = "tools/call"
            params = @{
                name = "editor.material.set_tessellation"
                arguments = @{
                    path = $MaterialPath
                    enabled = [bool]$original.enabled
                    displacement_scale = [double]$original.displacement_scale
                    displacement_center = [double]$original.displacement_center
                    target_edge_pixels = $temporaryTarget
                    maximum_factor = [double]$original.maximum_factor
                    up_facing_only = [bool]$original.up_facing_only
                    normal_threshold = [double]$original.normal_threshold
                    uv_edge_fade = [double]$original.uv_edge_fade
                }
            }
        } 2011
        if ($materialChanged.isError -or
            [double]$materialChanged.structuredContent.material.tessellation.target_edge_pixels -ne
                $temporaryTarget) {
            throw "Material tessellation mutation failed"
        }
        $materialRestored = Send-McpMessage @{
            jsonrpc = "2.0"; id = 2012; method = "tools/call"
            params = @{
                name = "editor.material.set_tessellation"
                arguments = @{
                    path = $MaterialPath
                    enabled = [bool]$original.enabled
                    displacement_scale = [double]$original.displacement_scale
                    displacement_center = [double]$original.displacement_center
                    target_edge_pixels = [double]$original.target_edge_pixels
                    maximum_factor = [double]$original.maximum_factor
                    up_facing_only = [bool]$original.up_facing_only
                    normal_threshold = [double]$original.normal_threshold
                    uv_edge_fade = [double]$original.uv_edge_fade
                }
            }
        } 2012
        if ($materialRestored.isError -or
            [double]$materialRestored.structuredContent.material.tessellation.target_edge_pixels -ne
                [double]$original.target_edge_pixels) {
            throw "Material tessellation restore failed"
        }
    }

    $exposure = Send-McpMessage @{
        jsonrpc = '2.0'; id = 101; method = 'tools/call'
        params = @{ name = 'render.set_exposure'; arguments = @{
            mode = 'auto'; metering = 'center'; compensation_ev = 0
            minimum_ev = -10; maximum_ev = 10
            low_percentile = 0.02; high_percentile = 0.98
            brighten_seconds = 1.0; darken_seconds = 0.25
        } }
    } 101
    if ($exposure.isError -or $exposure.structuredContent.mode_requested -cne 'auto') {
        throw 'Editor exposure control failed'
    }
    $grading = Send-McpMessage @{
        jsonrpc = '2.0'; id = 102; method = 'tools/call'
        params = @{ name = 'render.set_color_grading'; arguments = @{
            mode = 'trilinear'; size = 32
        } }
    } 102
    if ($grading.isError -or $grading.structuredContent.mode_requested -cne 'trilinear' -or
        $grading.structuredContent.size -ne 32) {
        throw 'Editor color-grading control failed'
    }
    $subsurface = Send-McpMessage @{
        jsonrpc = '2.0'; id = 103; method = 'tools/call'
        params = @{ name = 'render.set_subsurface'; arguments = @{ mode = 'full' } }
    } 103
    if ($subsurface.isError -or $subsurface.structuredContent.mode_requested -cne 'full') {
        throw 'Editor subsurface control failed'
    }
    $motionBlur = Send-McpMessage @{
        jsonrpc = '2.0'; id = 1031; method = 'tools/call'
        params = @{ name = 'render.set_motion_blur'; arguments = @{
            mode = 'camera'; quality = 'high'; shutter = 'centered'
            angle_degrees = 180; maximum_radius_pixels = 24
            camera_fade_start = 0; camera_fade_end = 0
        } }
    } 1031
    $motionState = Send-McpMessage @{
        jsonrpc = '2.0'; id = 1032; method = 'tools/call'
        params = @{ name = 'editor.get_state'; arguments = @{} }
    } 1032
    if ($motionBlur.isError -or
        $motionBlur.structuredContent.mode_actual -cne 'camera' -or
        $motionState.structuredContent.motion_blur.mode_actual -cne 'camera' -or
        $motionState.structuredContent.motion_blur.maximum_radius_pixels -ne 24) {
        throw 'Editor motion-blur control or state round-trip failed'
    }
    $motionBlurOff = Send-McpMessage @{
        jsonrpc = '2.0'; id = 1033; method = 'tools/call'
        params = @{ name = 'render.set_motion_blur'; arguments = @{
            mode = 'off'; quality = 'high'; shutter = 'centered'
            angle_degrees = 180; maximum_radius_pixels = 32
            camera_fade_start = 0; camera_fade_end = 0
        } }
    } 1033
    if ($motionBlurOff.isError) {
        throw 'Editor motion blur could not return to default off'
    }
    $rejectedMsaa = Send-McpMessage @{
        jsonrpc = '2.0'; id = 104; method = 'tools/call'
        params = @{ name = 'render.set_anti_aliasing'; arguments = @{ method = 'msaa2x' } }
    } 104
    if (-not $rejectedMsaa.isError) {
        throw 'Editor accepted MSAA while SSS full was requested'
    }
    $subsurfaceOff = Send-McpMessage @{
        jsonrpc = '2.0'; id = 105; method = 'tools/call'
        params = @{ name = 'render.set_subsurface'; arguments = @{ mode = 'off' } }
    } 105
    $msaa2 = Send-McpMessage @{
        jsonrpc = '2.0'; id = 106; method = 'tools/call'
        params = @{ name = 'render.set_anti_aliasing'; arguments = @{ method = 'msaa2x' } }
    } 106
    if ($subsurfaceOff.isError -or $msaa2.isError -or
        $msaa2.structuredContent.sample_count -ne 2) {
        throw 'Editor MSAA 2x round-trip failed'
    }
    $invalidSmaaMode = Send-McpMessage @{
        jsonrpc = '2.0'; id = 107; method = 'tools/call'
        params = @{ name = 'render.set_anti_aliasing'; arguments = @{ method = 'off'; smaa_mode = 't2x' } }
    } 107
    if (-not $invalidSmaaMode.isError) {
        throw 'Editor accepted smaa_mode with a non-SMAA method'
    }
    $smaaT2x = Send-McpMessage @{
        jsonrpc = '2.0'; id = 109; method = 'tools/call'
        params = @{ name = 'render.set_anti_aliasing'; arguments = @{ method = 'smaa'; smaa_mode = 't2x' } }
    } 109
    if ($smaaT2x.isError -or $smaaT2x.structuredContent.smaa_mode -cne 't2x' -or
        -not $smaaT2x.structuredContent.smaa_temporal -or
        $smaaT2x.structuredContent.smaa_history_valid -or
        $smaaT2x.structuredContent.smaa_history_incremental_bytes -ne 0) {
        throw 'Editor SMAA T2x round-trip failed'
    }
    $subsurface = Send-McpMessage @{
        jsonrpc = '2.0'; id = 108; method = 'tools/call'
        params = @{ name = 'render.set_subsurface'; arguments = @{ mode = 'full' } }
    } 108
    if ($subsurface.isError) { throw 'Editor failed to restore SSS after MSAA' }

    $assets = Send-McpMessage @{
        jsonrpc = "2.0"; id = 4; method = "tools/call"
        params = @{
            name = "editor.assets.list"
            arguments = @{ directory = ""; offset = 0; limit = 20 }
        }
    } 4
    if ($assets.isError) { throw "Unable to list editor assets" }

    $folder = Send-McpMessage @{
        jsonrpc = "2.0"; id = 5; method = "tools/call"
        params = @{
            name = "editor.scene.create_node"
            arguments = @{ name = "MCP Smoke"; kind = "folder" }
        }
    } 5
    if ($folder.isError) { throw "Unable to create editor node" }
    $folderId = $folder.structuredContent.node.id

    $ground = Send-McpMessage @{
        jsonrpc = "2.0"; id = 6; method = "tools/call"
        params = @{
            name = "editor.landscape.create_flat_ground"
            arguments = @{
                name = "MCP Ground"; parent = $folderId
                center = @(0, -1, 0); width = 20; depth = 12
            }
        }
    } 6
    if ($ground.isError) { throw "Unable to create flat terrain" }
    $groundId = $ground.structuredContent.node.id

    $update = Send-McpMessage @{
        jsonrpc = "2.0"; id = 7; method = "tools/call"
        params = @{
            name = "editor.scene.update_node"
            arguments = @{
                id = $groundId
                base_color = @(0.2, 0.45, 0.1, 1.0)
                roughness = 0.9
                model = 'subsurface'
                subsurface_profile = 'medium'
                subsurface_strength = 0.5
            }
        }
    } 7
    if ($update.isError -or -not $update.structuredContent.changed -or
        $update.structuredContent.node.pbr.model -cne 'subsurface' -or
        $update.structuredContent.node.pbr.subsurface_profile -cne 'medium' -or
        $update.structuredContent.node.pbr.subsurface_strength -ne 0.5) {
        throw "Unable to update authored ground material"
    }

    $selection = Send-McpMessage @{
        jsonrpc = "2.0"; id = 8; method = "tools/call"
        params = @{
            name = "editor.selection.set"
            arguments = @{ id = $groundId }
        }
    } 8
    if ($selection.isError -or
        $selection.structuredContent.selection.index -ne $groundId.index) {
        throw "Unable to select the authored ground"
    }

    # The same toggle as Shift-click must promote the last remaining member.
    foreach ($step in @(1, 2)) {
        $toggle = Send-McpMessage @{
            jsonrpc = "2.0"; id = (21000 + $step); method = "tools/call"
            params = @{
                name = "editor.selection.set"
                arguments = @{ id = $folderId; extend = $true }
            }
        } (21000 + $step)
        $expected = if ($step -eq 1) { $folderId } else { $groundId }
        if ($toggle.isError -or $toggle.structuredContent.selection_count -ne (3 - $step) -or
            $toggle.structuredContent.selection.index -ne $expected.index) {
            throw "Group selection failed to toggle the folder and restore the ground"
        }
    }

    $groundUuid = $ground.structuredContent.node.uuid
    if ([string]::IsNullOrWhiteSpace($groundUuid)) {
        throw "Created node did not expose a persistent uuid"
    }
    $foundByUuid = Send-McpMessage @{
        jsonrpc = "2.0"; id = 801; method = "tools/call"
        params = @{
            name = "editor.scene.find_by_uuid"
            arguments = @{ uuid = $groundUuid }
        }
    } 801
    if ($foundByUuid.isError -or
        $foundByUuid.structuredContent.node.id.index -ne $groundId.index -or
        $foundByUuid.structuredContent.node.uuid -cne $groundUuid) {
        throw "editor.scene.find_by_uuid failed to resolve created node"
    }
    $setCollider = Send-McpMessage @{
        jsonrpc = "2.0"; id = 802; method = "tools/call"
        params = @{
            name = "editor.scene.set_collider"
            arguments = @{
                id = $groundId
                shape = "box"
                half_extents = @(10.0, 0.5, 6.0)
                is_trigger = $false
                collision_layer = 3
            }
        }
    } 802
    if ($setCollider.isError -or
        $setCollider.structuredContent.node.collider.shape -cne "box" -or
        $setCollider.structuredContent.node.collider.collision_layer -ne 3) {
        throw "editor.scene.set_collider failed to attach box collider"
    }

    $duplicate = Send-McpMessage @{
        jsonrpc = "2.0"; id = 9; method = "tools/call"
        params = @{
            name = "editor.scene.duplicate_node"
            arguments = @{ id = $groundId }
        }
    } 9
    if ($duplicate.isError -or
        $duplicate.structuredContent.duplicated_nodes -ne 1 -or
        $duplicate.structuredContent.node.uuid -ceq $groundUuid -or
        $duplicate.structuredContent.node.collider.shape -cne "box") {
        throw "Unable to duplicate the selected authored ground with fresh UUID and collider"
    }

    $removeCollider = Send-McpMessage @{
        jsonrpc = "2.0"; id = 803; method = "tools/call"
        params = @{
            name = "editor.scene.remove_collider"
            arguments = @{ id = $duplicate.structuredContent.node.id }
        }
    } 803
    if ($removeCollider.isError -or
        -not $removeCollider.structuredContent.changed -or
        $null -ne $removeCollider.structuredContent.node.collider) {
        throw "editor.scene.remove_collider failed to detach collider"
    }

    $dupId = $duplicate.structuredContent.node.id
    $setRb = Send-McpMessage @{
        jsonrpc = "2.0"; id = 804; method = "tools/call"
        params = @{
            name = "editor.scene.set_rigid_body"
            arguments = @{
                id = $dupId
                motion_type = "dynamic"
                mass = 24.5
                restitution = 0.35
                friction = 0.65
            }
        }
    } 804
    if ($setRb.isError -or
        $setRb.structuredContent.node.rigid_body.motion_type -cne "dynamic" -or
        [double]$setRb.structuredContent.node.rigid_body.mass -ne 24.5) {
        throw "editor.scene.set_rigid_body failed to attach dynamic rigid body"
    }

    $assetRootPath = [string]$before.structuredContent.asset_root
    if (-not [string]::IsNullOrWhiteSpace($assetRootPath)) {
        $prefabsDir = Join-Path $assetRootPath "prefabs"
        if (-not (Test-Path $prefabsDir)) {
            $script:smokePrefabDirCreated = $true
        }
        $script:smokePrefabFile = Join-Path $prefabsDir "_mcp_smoke_test.naneprefab.json"
        $savesDir = Join-Path $assetRootPath "saves"
        if (-not (Test-Path $savesDir)) {
            $script:smokeSaveDirCreated = $true
        }
        $script:smokeSaveFile = Join-Path $savesDir "_mcp_smoke_test.nanesave.json"
    }

    $savePrefab = Send-McpMessage @{
        jsonrpc = "2.0"; id = 805; method = "tools/call"
        params = @{
            name = "editor.prefab.save"
            arguments = @{
                id = $dupId
                path = "prefabs/_mcp_smoke_test.naneprefab.json"
                zero_root_translation = $true
                attach_instance = $false
            }
        }
    } 805
    if ($savePrefab.isError -or
        $savePrefab.structuredContent.path -cne "prefabs/_mcp_smoke_test.naneprefab.json") {
        throw "editor.prefab.save failed to write sandboxed prefab asset"
    }

    $instPrefab = Send-McpMessage @{
        jsonrpc = "2.0"; id = 806; method = "tools/call"
        params = @{
            name = "editor.prefab.instantiate"
            arguments = @{
                path = "prefabs/_mcp_smoke_test.naneprefab.json"
                root_name = "MCP Spawned Prefab"
                translation = @(4.0, 2.0, -3.0)
                overrides = @(
                    @{
                        node_index = 0
                        rigid_body = @{
                            motion_type = "kinematic"
                            mass = 55.0
                        }
                    }
                )
            }
        }
    } 806
    if ($instPrefab.isError -or
        $instPrefab.structuredContent.instantiated_nodes -ne 1 -or
        $instPrefab.structuredContent.root.uuid -ceq $duplicate.structuredContent.node.uuid -or
        -not $instPrefab.structuredContent.root.prefab_instance.is_prefab_root -or
        $instPrefab.structuredContent.root.rigid_body.motion_type -cne "kinematic" -or
        [double]$instPrefab.structuredContent.root.rigid_body.mass -ne 55.0) {
        throw "editor.prefab.instantiate failed to spawn overridden prefab instance"
    }

    $spawnedId = $instPrefab.structuredContent.root.id
    $unpackPrefab = Send-McpMessage @{
        jsonrpc = "2.0"; id = 807; method = "tools/call"
        params = @{
            name = "editor.prefab.unpack"
            arguments = @{ id = $spawnedId }
        }
    } 807
    if ($unpackPrefab.isError -or
        $unpackPrefab.structuredContent.unpacked_nodes -ne 1 -or
        $null -ne $unpackPrefab.structuredContent.root.prefab_instance) {
        throw "editor.prefab.unpack failed to detach prefab instance metadata"
    }

    $deleteSpawned = Send-McpMessage @{
        jsonrpc = "2.0"; id = 808; method = "tools/call"
        params = @{
            name = "editor.scene.delete_node"
            arguments = @{ id = $spawnedId }
        }
    } 808
    if ($deleteSpawned.isError) {
        throw "editor.scene.delete_node failed to clean up spawned prefab"
    }

    $removeRb = Send-McpMessage @{
        jsonrpc = "2.0"; id = 809; method = "tools/call"
        params = @{
            name = "editor.scene.remove_rigid_body"
            arguments = @{ id = $dupId }
        }
    } 809
    if ($removeRb.isError -or
        -not $removeRb.structuredContent.changed -or
        $null -ne $removeRb.structuredContent.node.rigid_body) {
        throw "editor.scene.remove_rigid_body failed to detach rigid body"
    }

    $setAudioSrc = Send-McpMessage @{
        jsonrpc = "2.0"; id = 811; method = "tools/call"
        params = @{
            name = "editor.scene.set_audio_source"
            arguments = @{
                id = $dupId
                asset_path = "audio/campfire.naneaudio.json"
                bus = "sfx"
                volume = 0.85
                pitch = 1.1
                spatial = $true
                min_distance = 2.0
                max_distance = 32.0
                occlusion = $true
            }
        }
    } 811
    if ($setAudioSrc.isError -or
        -not $setAudioSrc.structuredContent.changed -or
        $setAudioSrc.structuredContent.node.audio_source.asset_path -cne "audio/campfire.naneaudio.json" -or
        $setAudioSrc.structuredContent.node.audio_source.bus -cne "sfx" -or
        -not $setAudioSrc.structuredContent.node.audio_source.occlusion) {
        throw "editor.scene.set_audio_source failed to attach spatial audio emitter"
    }

    $setAudioListener = Send-McpMessage @{
        jsonrpc = "2.0"; id = 812; method = "tools/call"
        params = @{
            name = "editor.scene.set_audio_listener"
            arguments = @{
                id = $folderId
                enabled = $true
                volume_scale = 0.95
                doppler_scale = 1.25
            }
        }
    } 812
    if ($setAudioListener.isError -or
        -not $setAudioListener.structuredContent.changed -or
        [double]$setAudioListener.structuredContent.node.audio_listener.doppler_scale -ne 1.25) {
        throw "editor.scene.set_audio_listener failed to attach listener component"
    }

    $setReverbZone = Send-McpMessage @{
        jsonrpc = "2.0"; id = 813; method = "tools/call"
        params = @{
            name = "editor.scene.set_reverb_zone"
            arguments = @{
                id = $groundId
                inner_radius = 4.0
                outer_radius = 16.0
                wet_level = 0.35
                decay_seconds = 2.5
                damping = 0.4
            }
        }
    } 813
    if ($setReverbZone.isError -or
        -not $setReverbZone.structuredContent.changed -or
        [double]$setReverbZone.structuredContent.node.reverb_zone.decay_seconds -ne 2.5) {
        throw "editor.scene.set_reverb_zone failed to attach reverb zone component"
    }

    $setSfxBus = Send-McpMessage @{
        jsonrpc = "2.0"; id = 814; method = "tools/call"
        params = @{
            name = "editor.audio.set_bus"
            arguments = @{
                bus = "sfx"
                volume = 0.6
                muted = $true
            }
        }
    } 814
    if ($setSfxBus.isError -or
        $setSfxBus.structuredContent.bus -cne "sfx" -or
        -not $setSfxBus.structuredContent.muted) {
        throw "editor.audio.set_bus failed to update SFX bus"
    }

    $audioState = Send-McpMessage @{
        jsonrpc = "2.0"; id = 815; method = "tools/call"
        params = @{ name = "editor.get_state"; arguments = @{} }
    } 815
    if ($audioState.isError -or
        -not $audioState.structuredContent.audio.initialized -or
        $audioState.structuredContent.audio_source_count -ne ($before.structuredContent.audio_source_count + 1) -or
        $audioState.structuredContent.audio_listener_count -ne ($before.structuredContent.audio_listener_count + 1) -or
        $audioState.structuredContent.reverb_zone_count -ne ($before.structuredContent.reverb_zone_count + 1) -or
        -not $audioState.structuredContent.audio.buses.sfx.muted) {
        throw "editor.get_state did not report live audio components and mixer bus state"
    }

    $stopPreview = Send-McpMessage @{
        jsonrpc = "2.0"; id = 816; method = "tools/call"
        params = @{
            name = "editor.audio.preview"
            arguments = @{ stop = $true }
        }
    } 816
    if ($stopPreview.isError -or $stopPreview.structuredContent.audio.preview_playing) {
        throw "editor.audio.preview(stop=true) failed"
    }

    $restoreSfxBus = Send-McpMessage @{
        jsonrpc = "2.0"; id = 817; method = "tools/call"
        params = @{
            name = "editor.audio.set_bus"
            arguments = @{
                bus = "sfx"
                volume = 1.0
                muted = $false
            }
        }
    } 817
    if ($restoreSfxBus.isError -or $restoreSfxBus.structuredContent.muted) {
        throw "editor.audio.set_bus failed to restore SFX bus"
    }

    $removeAudioSrc = Send-McpMessage @{
        jsonrpc = "2.0"; id = 818; method = "tools/call"
        params = @{ name = "editor.scene.remove_audio_source"; arguments = @{ id = $dupId } }
    } 818
    $removeAudioListener = Send-McpMessage @{
        jsonrpc = "2.0"; id = 819; method = "tools/call"
        params = @{ name = "editor.scene.remove_audio_listener"; arguments = @{ id = $folderId } }
    } 819
    $removeReverbZone = Send-McpMessage @{
        jsonrpc = "2.0"; id = 820; method = "tools/call"
        params = @{ name = "editor.scene.remove_reverb_zone"; arguments = @{ id = $groundId } }
    } 820
    if ($removeAudioSrc.isError -or $null -ne $removeAudioSrc.structuredContent.node.audio_source -or
        $removeAudioListener.isError -or $null -ne $removeAudioListener.structuredContent.node.audio_listener -or
        $removeReverbZone.isError -or $null -ne $removeReverbZone.structuredContent.node.reverb_zone) {
        throw "editor.scene.remove_audio_* failed to detach audio components"
    }

    $setAnimator = Send-McpMessage @{
        jsonrpc = "2.0"; id = 821; method = "tools/call"
        params = @{
            name = "editor.scene.set_animator"
            arguments = @{
                id = $dupId
                mode = "state_machine"
                clip_name = "walk"
                secondary_clip_name = "idle"
                root_motion_enabled = $true
                foot_ik_enabled = $true
                look_at_ik_enabled = $true
                look_at_target_world = @(1.0, 1.5, 2.0)
            }
        }
    } 821
    if ($setAnimator.isError -or
        -not $setAnimator.structuredContent.changed -or
        $setAnimator.structuredContent.node.animator.mode -cne "state_machine" -or
        $setAnimator.structuredContent.node.animator.clip_name -cne "walk" -or
        -not $setAnimator.structuredContent.node.animator.foot_ik_enabled) {
        throw "editor.scene.set_animator failed to attach animator component"
    }

    $animPreviewStart = Send-McpMessage @{
        jsonrpc = "2.0"; id = 822; method = "tools/call"
        params = @{
            name = "editor.animation.preview"
            arguments = @{
                id = $dupId
                clip_name = "walk"
                playing = $false
                time_seconds = 0.25
            }
        }
    } 822
    if ($animPreviewStart.isError -or
        -not $animPreviewStart.structuredContent.preview_active) {
        throw "editor.animation.preview failed to activate Edit-mode preview"
    }

    $animPreviewStop = Send-McpMessage @{
        jsonrpc = "2.0"; id = 823; method = "tools/call"
        params = @{
            name = "editor.animation.preview"
            arguments = @{
                id = $dupId
                stop = $true
            }
        }
    } 823
    if ($animPreviewStop.isError -or
        $animPreviewStop.structuredContent.preview_active) {
        throw "editor.animation.preview failed to stop Edit-mode preview"
    }

    $setGameplay = Send-McpMessage @{
        jsonrpc = "2.0"; id = 824; method = "tools/call"
        params = @{
            name = "editor.scene.set_gameplay"
            arguments = @{
                id = $dupId
                behavior = "collectible"
                tag = "smoke_coin"
                interaction_radius = 2.5
                custom_param_0 = 25.0
                persist_save_state = $true
            }
        }
    } 824
    if ($setGameplay.isError -or
        -not $setGameplay.structuredContent.changed -or
        $setGameplay.structuredContent.node.gameplay.behavior -cne "collectible" -or
        $setGameplay.structuredContent.node.gameplay.tag -cne "smoke_coin") {
        throw "editor.scene.set_gameplay failed to attach gameplay component"
    }

    $stateWithGameplay = Send-McpMessage @{
        jsonrpc = "2.0"; id = 825; method = "tools/call"
        params = @{ name = "editor.get_state"; arguments = @{} }
    } 825
    if ($stateWithGameplay.isError -or
        [int]$stateWithGameplay.structuredContent.animator_count -lt 1 -or
        [int]$stateWithGameplay.structuredContent.gameplay_count -lt 1 -or
        $null -eq $stateWithGameplay.structuredContent.animation_gameplay) {
        throw "editor.get_state missing Stage 4 animation/gameplay counters"
    }

    $startPlay = Send-McpMessage @{
        jsonrpc = "2.0"; id = 826; method = "tools/call"
        params = @{
            name = "editor.gameplay.save_or_load"
            arguments = @{ action = "start_play" }
        }
    } 826
    if ($startPlay.isError -or
        -not $startPlay.structuredContent.gameplay_active) {
        throw "editor.gameplay.save_or_load start_play failed"
    }

    $saveGame = Send-McpMessage @{
        jsonrpc = "2.0"; id = 827; method = "tools/call"
        params = @{
            name = "editor.gameplay.save_or_load"
            arguments = @{
                action = "save"
                path = "saves/_mcp_smoke_test.nanesave.json"
            }
        }
    } 827
    if ($saveGame.isError -or
        (-not [string]::IsNullOrWhiteSpace($script:smokeSaveFile) -and
         -not (Test-Path $script:smokeSaveFile))) {
        throw "editor.gameplay.save_or_load save failed"
    }

    $loadGame = Send-McpMessage @{
        jsonrpc = "2.0"; id = 828; method = "tools/call"
        params = @{
            name = "editor.gameplay.save_or_load"
            arguments = @{
                action = "load"
                path = "saves/_mcp_smoke_test.nanesave.json"
            }
        }
    } 828
    if ($loadGame.isError) {
        throw "editor.gameplay.save_or_load load failed"
    }

    $stopPlay = Send-McpMessage @{
        jsonrpc = "2.0"; id = 829; method = "tools/call"
        params = @{
            name = "editor.gameplay.save_or_load"
            arguments = @{ action = "stop_play" }
        }
    } 829
    if ($stopPlay.isError -or
        $stopPlay.structuredContent.gameplay_active -or
        $stopPlay.structuredContent.mode -cne "edit") {
        throw "editor.gameplay.save_or_load stop_play failed"
    }

    $removeAnimator = Send-McpMessage @{
        jsonrpc = "2.0"; id = 830; method = "tools/call"
        params = @{ name = "editor.scene.remove_animator"; arguments = @{ id = $dupId } }
    } 830
    $removeGameplay = Send-McpMessage @{
        jsonrpc = "2.0"; id = 831; method = "tools/call"
        params = @{ name = "editor.scene.remove_gameplay"; arguments = @{ id = $dupId } }
    } 831
    if ($removeAnimator.isError -or -not $removeAnimator.structuredContent.changed -or
        $null -ne $removeAnimator.structuredContent.node.animator -or
        $removeGameplay.isError -or -not $removeGameplay.structuredContent.changed -or
        $null -ne $removeGameplay.structuredContent.node.gameplay) {
        throw "editor.scene.remove_animator / remove_gameplay failed to detach components"
    }

    $reselectDup = Send-McpMessage @{
        jsonrpc = "2.0"; id = 810; method = "tools/call"
        params = @{
            name = "editor.selection.set"
            arguments = @{ id = $dupId }
        }
    } 810
    if ($reselectDup.isError) {
        throw "editor.selection.set failed to restore duplicate selection"
    }

    $focus = Send-McpMessage @{
        jsonrpc = "2.0"; id = 10; method = "tools/call"
        params = @{
            name = "editor.camera.focus_selection"
            arguments = @{}
        }
    } 10
    if ($focus.isError) { throw "Unable to focus the editor selection" }

    $nodes = Send-McpMessage @{
        jsonrpc = "2.0"; id = 11; method = "tools/call"
        params = @{
            name = "editor.scene.list_nodes"
            arguments = @{ offset = 0; limit = 100 }
        }
    } 11
    if ($nodes.isError -or
        $nodes.structuredContent.total -ne $before.structuredContent.node_count + 3) {
        throw "Editor scene mutations are not visible through list_nodes"
    }

    $point = Send-McpMessage @{
        jsonrpc = "2.0"; id = 12; method = "tools/call"
        params = @{
            name = "editor.scene.create_node"
            arguments = @{
                name = "MCP Point Light"; kind = "point_light"; parent = $folderId
                translation = @(-2, 3, -4); light_color = @(1.0, 0.25, 0.1)
                intensity_candela = 180; light_range = 12
            }
        }
    } 12
    if ($point.isError -or $point.structuredContent.node.light.intensity_candela -ne 180) {
        throw "Unable to create a typed point light"
    }

    $spot = Send-McpMessage @{
        jsonrpc = "2.0"; id = 13; method = "tools/call"
        params = @{
            name = "editor.scene.create_node"
            arguments = @{
                name = "MCP Spot Light"; kind = "spot_light"; parent = $folderId
                translation = @(2, 4, -2); rotation_degrees = @(-45, 0, 0)
                light_color = @(0.1, 0.35, 1.0); intensity_candela = 240
                light_range = 18; inner_cone_degrees = 10; outer_cone_degrees = 28
            }
        }
    } 13
    if ($spot.isError -or $spot.structuredContent.node.light.outer_cone_degrees -ne 28) {
        throw "Unable to create a typed spot light"
    }
    $spotId = $spot.structuredContent.node.id

    $spotPatch = Send-McpMessage @{
        jsonrpc = "2.0"; id = 14; method = "tools/call"
        params = @{
            name = "editor.scene.update_node"
            arguments = @{ id = $spotId; intensity_candela = 320; inner_cone_degrees = 12 }
        }
    } 14
    if ($spotPatch.isError -or -not $spotPatch.structuredContent.changed -or
        $spotPatch.structuredContent.node.light.intensity_candela -ne 320 -or
        $spotPatch.structuredContent.node.light.outer_cone_degrees -ne 28) {
        throw "Partial spot-light patch did not preserve the remaining cone fields"
    }

    $rejectedSpot = Send-McpMessage @{
        jsonrpc = "2.0"; id = 15; method = "tools/call"
        params = @{
            name = "editor.scene.update_node"
            arguments = @{ id = $spotId; inner_cone_degrees = 40 }
        }
    } 15
    if (-not $rejectedSpot.isError) {
        throw "Inverted spot cone was accepted"
    }

    $lightNodes = Send-McpMessage @{
        jsonrpc = "2.0"; id = 16; method = "tools/call"
        params = @{
            name = "editor.scene.list_nodes"
            arguments = @{ offset = 0; limit = 100 }
        }
    } 16
    if ($lightNodes.isError -or
        $lightNodes.structuredContent.total -ne $before.structuredContent.node_count + 5) {
        throw "Point and spot lights are not visible through list_nodes"
    }

    $screenshot = Send-McpMessage @{
        jsonrpc = "2.0"; id = 17; method = "tools/call"
        params = @{ name = "capture.screenshot"; arguments = @{} }
    } 17
    $image = $screenshot.content |
        Where-Object { $_.type -eq "image" } |
        Select-Object -First 1
    if ($screenshot.isError -or $null -eq $image -or $image.mimeType -ne "image/png") {
        throw "Editor screenshot did not return PNG ImageContent"
    }
    if (-not [string]::IsNullOrWhiteSpace($ScreenshotPath)) {
        [System.IO.File]::WriteAllBytes(
            $ScreenshotPath,
            [Convert]::FromBase64String($image.data))
    }

    $clusterState = Send-McpMessage @{
        jsonrpc = "2.0"; id = 18; method = "tools/call"
        params = @{ name = "editor.get_state"; arguments = @{} }
    } 18
    if ($clusterState.isError -or
        $clusterState.structuredContent.local_light_backend_actual -cne $LocalLighting -or
        $clusterState.structuredContent.local_light_count -ne ($before.structuredContent.local_light_count + 2) -or
        ($LocalLighting -eq 'clustered' -and
         $clusterState.structuredContent.local_light_assignments -le 0) -or
        $clusterState.structuredContent.local_light_dropped -ne 0) {
        throw "Requested local-light backend did not produce valid statistics"
    }
    if ($clusterState.structuredContent.exposure.mode_requested -cne 'auto' -or
        $clusterState.structuredContent.color_grading.mode_requested -cne 'trilinear' -or
        $clusterState.structuredContent.color_grading.size -ne 32 -or
        $clusterState.structuredContent.subsurface.mode_requested -cne 'full' -or
         $clusterState.structuredContent.subsurface.mode_actual -cne 'full' -or
         -not $clusterState.structuredContent.subsurface.provisioned -or
         $clusterState.structuredContent.subsurface.resident_bytes -le 0 -or
         $clusterState.structuredContent.anti_aliasing.method -cne 'smaa' -or
         $clusterState.structuredContent.anti_aliasing.smaa_mode -cne 't2x' -or
         -not $clusterState.structuredContent.anti_aliasing.smaa_temporal -or
         -not $clusterState.structuredContent.anti_aliasing.smaa_history_valid -or
         $clusterState.structuredContent.anti_aliasing.smaa_history_resident_bytes -le 0 -or
         $clusterState.structuredContent.anti_aliasing.smaa_history_incremental_bytes -ne 0) {
        throw 'Editor display controls did not round-trip through editor.get_state'
    }

    $undo = Send-McpMessage @{
        jsonrpc = "2.0"; id = 19; method = "tools/call"
        params = @{ name = "editor.history.undo"; arguments = @{} }
    } 19
    if ($undo.isError -or -not $undo.structuredContent.undone) {
        throw "Editor undo failed"
    }

    # Both clicks intersect the front object's world bounds. Only the center
    # hits its thin diagonal mesh. The second click must reach the back wall.
    $wall = Send-McpMessage @{
        jsonrpc = '2.0'; id = 21010; method = 'tools/call'
        params = @{ name = 'editor.scene.create_node'; arguments = @{
            kind = 'cube'; name = 'Pick wall'; translation = @(0, 500, -8); scale = @(12, 12, 1)
        } }
    } 21010
    $bar = Send-McpMessage @{
        jsonrpc = '2.0'; id = 21011; method = 'tools/call'
        params = @{ name = 'editor.scene.create_node'; arguments = @{
            kind = 'cube'; name = 'Pick diagonal'; translation = @(0, 500, 0)
            rotation_degrees = @(0, 0, 45); scale = @(4, 0.15, 0.15)
        } }
    } 21011
    if ($wall.isError -or $bar.isError) { throw 'Unable to create overlapping pick targets' }
    $selectBar = Send-McpMessage @{
        jsonrpc = '2.0'; id = 21012; method = 'tools/call'
        params = @{ name = 'editor.selection.set'; arguments = @{ id = $bar.structuredContent.node.id } }
    } 21012
    $focusBar = Send-McpMessage @{
        jsonrpc = '2.0'; id = 21013; method = 'tools/call'
        params = @{ name = 'editor.camera.focus_selection'; arguments = @{} }
    } 21013
    if ($selectBar.isError -or $focusBar.isError) { throw 'Unable to frame the diagonal' }
    if ($Fullscreen) {
        $entered = Set-SmokeSceneFullscreen $true 21100
        if ($entered.selection.index -ne $bar.structuredContent.node.id.index) {
            throw 'Lost the active selection when entering fullscreen'
        }
    }
    foreach ($step in @(0, 1, 2)) {
        $pick = Send-McpMessage @{
            jsonrpc = '2.0'; id = (21014 + $step); method = 'tools/call'
            params = @{ name = 'editor.selection.set'; arguments = @{
                viewport_x = 0.5; viewport_y = $(if ($step) { 0.4 } else { 0.5 }); extend = ($step -ne 0)
            } }
        } (21014 + $step)
        $hit = if ($step) { $wall } else { $bar }
        $active = if ($step -eq 1) { $wall } else { $bar }
        if ($pick.isError -or $pick.structuredContent.hit.index -ne $hit.structuredContent.node.id.index -or
            $pick.structuredContent.selection.index -ne $active.structuredContent.node.id.index -or
            $pick.structuredContent.selection_count -ne (1 + $step % 2)) {
            throw "Viewport pick $step missed the visible mesh or toggled the wrong node"
        }
    }

    if ($Fullscreen) {
        $restored = Set-SmokeSceneFullscreen $false 21200
        if ($restored.selection.index -ne $bar.structuredContent.node.id.index -or
            $restored.selection_count -ne 1 -or $restored.gizmo.operation -ne $entered.gizmo.operation) {
            throw 'Lost the selection or gizmo operation when leaving fullscreen'
        }
    }

    $quit = Send-McpMessage @{
        jsonrpc = "2.0"; id = 20; method = "tools/call"
        params = @{ name = "engine.quit"; arguments = @{} }
    } 20
    if (-not $quit.structuredContent.shutting_down) {
        throw "engine.quit was not acknowledged"
    }
    $process.StandardInput.Close()
    if (-not $process.WaitForExit(15000)) {
        throw "MCP editor did not exit after engine.quit"
    }
    $stderr = $stderrTask.Result
    if ($process.ExitCode -ne 0) {
        throw "MCP editor exited with $($process.ExitCode):`n$stderr"
    }
    if ($stderr -match '\[Vulkan ERROR\]|Validation Error|VUID-|SYNC-HAZARD|AddressSanitizer|Live GPU allocations: [1-9]') {
        throw "Editor validation reported an error:`n$stderr"
    }

    [pscustomobject]@{
        protocol = $initialize.protocolVersion
        tools = $toolNames.Count
        initial_nodes = $before.structuredContent.node_count
        listed_nodes = $nodes.structuredContent.total
        listed_assets = $assets.structuredContent.total
        screenshot_width = $screenshot.structuredContent.width
        screenshot_height = $screenshot.structuredContent.height
        validation = [bool]$Validation
        exposure_mode = $exposure.structuredContent.mode_actual
        color_grading = $grading.structuredContent.mode_actual
        subsurface = $clusterState.structuredContent.subsurface
        exit_code = $process.ExitCode
    } | ConvertTo-Json -Compress
}
finally {
    if (-not $process.HasExited) {
        $process.Kill()
        $process.WaitForExit()
    }
    $process.Dispose()
    if (-not [string]::IsNullOrWhiteSpace($smokePrefabFile) -and (Test-Path $smokePrefabFile)) {
        Remove-Item -LiteralPath $smokePrefabFile -Force -ErrorAction SilentlyContinue
        $prefabParent = Split-Path -Parent $smokePrefabFile
        if ($smokePrefabDirCreated -and (Test-Path $prefabParent) -and
            @(Get-ChildItem -LiteralPath $prefabParent -Force).Count -eq 0) {
            Remove-Item -LiteralPath $prefabParent -Force -ErrorAction SilentlyContinue
        }
    }
    if (-not [string]::IsNullOrWhiteSpace($smokeSaveFile) -and (Test-Path $smokeSaveFile)) {
        Remove-Item -LiteralPath $smokeSaveFile -Force -ErrorAction SilentlyContinue
        $saveParent = Split-Path -Parent $smokeSaveFile
        if ($smokeSaveDirCreated -and (Test-Path $saveParent) -and
            @(Get-ChildItem -LiteralPath $saveParent -Force).Count -eq 0) {
            Remove-Item -LiteralPath $saveParent -Force -ErrorAction SilentlyContinue
        }
    }
}
