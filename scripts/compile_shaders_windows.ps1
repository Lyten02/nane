param([switch]$SpomOnly, [switch]$TressFxOnly, [switch]$ModelOnly, [switch]$WeatherOnly)
$ErrorActionPreference = "Stop"

$rendererRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$shaderRoot = Join-Path $rendererRoot "shaders"
$outputRoot = Join-Path $shaderRoot "spv"
$smaaInclude = Join-Path $shaderRoot "third_party\smaa"

function Resolve-VulkanTool {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [switch]$AllowMissing
    )

    if ($env:VULKAN_SDK) {
        $sdkCandidate = Join-Path $env:VULKAN_SDK "Bin\$Name"
        if (Test-Path -LiteralPath $sdkCandidate) {
            return $sdkCandidate
        }
    }
    $localCandidate = Join-Path $rendererRoot ".tools\glslang-main\bin\$Name"
    if (Test-Path -LiteralPath $localCandidate) {
        return $localCandidate
    }
    $command = Get-Command $Name -ErrorAction SilentlyContinue
    if ($command) {
        return $command.Source
    }
    if ($AllowMissing) {
        return $null
    }
    throw "$Name was not found. Install the Vulkan SDK or add its Bin directory to PATH."
}

$glslang = Resolve-VulkanTool "glslangValidator.exe"
$spirvOpt = Resolve-VulkanTool "spirv-opt.exe" -AllowMissing
$spirvVal = Resolve-VulkanTool "spirv-val.exe" -AllowMissing
New-Item -ItemType Directory -Force -Path $outputRoot | Out-Null

if (!$SpomOnly -and !$ModelOnly -and !$WeatherOnly) {
    $dxc = Resolve-VulkanTool "dxc.exe"
    $tressfx = Join-Path $outputRoot 'tressfx.comp.spv'
    # DXC's Vulkan 1.2 target emits SPIR-V 1.5 as required by the engine.
    & $dxc -T cs_6_0 -E main -spirv '-fspv-target-env=vulkan1.2' -O3 -Ges -WX -Fo $tressfx (Join-Path $shaderRoot 'tressfx.comp.hlsl')
    if ($LASTEXITCODE -ne 0) { throw "TressFX compilation failed" }
    if ($spirvVal) {
        & $spirvVal --target-env vulkan1.3 $tressfx
        if ($LASTEXITCODE -ne 0) { throw "TressFX validation failed" }
    }
}

function Compile-Shader {
    param(
        [Parameter(Mandatory = $true)][string]$Source,
        [Parameter(Mandatory = $true)][string]$Output,
        [string[]]$ExtraArguments = @()
    )

    if ($TressFxOnly -and $Source -notin @('model_skinning.comp','tressfx.vert')) { return }
    if ($SpomOnly -and $Output -notlike '*spom*') { return }
    if ($WeatherOnly -and $Source -notin @('clouds.frag','fog.frag','scene_visibility.comp',
            'cloud_density_bake.comp','cloud_shadow_bake.comp','snowfall.vert','snowfall.frag','rain.vert','rain.frag')) { return }
    if ($ModelOnly -and $Source -notlike 'editor_model*.frag' -and $Source -notin @('editor_model.vert','editor_model_aa.vert')) { return }
    # Inline the spectral evaluation so height-only breaker searches can omit the analytic normal.
    if ($Source -eq 'ocean.frag') { $ExtraArguments += '-Os' }
    $sourcePath = Join-Path $shaderRoot $Source
    $outputPath = Join-Path $outputRoot $Output
    $arguments = @(
        "-V",
        "--target-env", "vulkan1.3",
        "--target-env", "spirv1.5",
        "--spirv-val",
        "-I$shaderRoot",
        "-o", $outputPath
    ) + $ExtraArguments + @($sourcePath)
    & $glslang @arguments
    if ($LASTEXITCODE -ne 0) {
        throw "glslangValidator failed for $Source"
    }
    if ($spirvOpt -and ($Source -like 'editor_model*.frag' -or
            $Source -in @('spom_depth.frag', 'subsurface_blur.frag', 'octahedral_impostor.frag'))) {
        & $spirvOpt -O $outputPath -o $outputPath
        if ($LASTEXITCODE -ne 0) {
            throw "spirv-opt failed for $Output"
        }
    }
    if ($spirvVal) {
        & $spirvVal --target-env vulkan1.3 $outputPath
        if ($LASTEXITCODE -ne 0) {
            throw "spirv-val failed for $Output"
        }
    }
    if ($Source -in @('editor_model.frag','editor_model_aa.frag','editor_model.vert','editor_model_aa.vert') -and
        $ExtraArguments -notcontains '-DNANE_STATIC_BATCH=1' -and $ExtraArguments -notcontains '-DNANE_SPOM=1' -and
        $ExtraArguments -notcontains '-DNANE_MESH_STAGE=1' -and $ExtraArguments -notcontains '-DNANE_MESH_FRAGMENT=1') {
        Compile-Shader -Source $Source -Output ("batch_" + $Output) -ExtraArguments ($ExtraArguments + '-DNANE_STATIC_BATCH=1')
        if ($Source.EndsWith('.frag')) {
            Compile-Shader -Source $Source -Output ("batch_shared_" + $Output) -ExtraArguments ($ExtraArguments + @('-DNANE_STATIC_BATCH=1','-DNANE_SHARED_MAPS=1'))
        }
    }
    if ($ExtraArguments -notcontains '-DNANE_STATIC_BATCH=1' -and $Source -in @('editor_model.frag','editor_model_aa.frag','editor_model_transparent.frag',
                      'editor_model_aa_transparent.frag','editor_model_wboit.frag') -and
        $ExtraArguments -notcontains '-DNANE_MESH_FRAGMENT=1' -and $ExtraArguments -notcontains '-DNANE_SPOM=1') {
        Compile-Shader -Source $Source -Output ("mesh_" + $Output) -ExtraArguments ($ExtraArguments + '-DNANE_MESH_FRAGMENT=1')
    }
}

# Every ordinary source must get fresh SPIR-V. SMAA's preset shaders are
# compiled separately below; a hand-maintained subset previously missed sky.vert.
$presetShaders = @(
    'smaa_edge.frag',
    'smaa_blend.frag',
    'smaa_neighborhood.frag',
    'smaa_neighborhood_history.frag',
    'motion_blur.frag'
)
$regularShaders = Get-ChildItem -LiteralPath $shaderRoot -File |
    Where-Object { $_.Extension -in @('.vert', '.tesc', '.tese', '.frag', '.comp') -and $_.Name -notin $presetShaders } |
    Sort-Object Name
foreach ($shader in $regularShaders) {
    $extraArguments = @()
    if ($shader.Name -eq 'workload.comp') {
        # Preserve the benchmark's existing inlined/SSA SPIR-V; rebuilding it
        # without size optimization introduced unrelated function/local traffic.
        $extraArguments = @('-Os')
    }
    Compile-Shader -Source $shader.Name -Output ($shader.Name + '.spv') -ExtraArguments $extraArguments
}
Compile-Shader -Source 'tressfx.vert' -Output 'tressfx_aa.vert.spv' -ExtraArguments @('-DNANE_TEMPORAL=1')
Compile-Shader -Source 'fog.frag' -Output 'fog_trace.frag.spv' -ExtraArguments @('-DNANE_FOG_TRACE=1')
Compile-Shader -Source 'fog.frag' -Output 'fog_resolve.frag.spv' -ExtraArguments @('-DNANE_FOG_RESOLVE=1')
Compile-Shader -Source 'clouds.frag' -Output 'cloud_trace.frag.spv' -ExtraArguments @('-DNANE_CLOUD_TRACE=1')
Compile-Shader -Source 'clouds.frag' -Output 'cloud_resolve.frag.spv' -ExtraArguments @('-DNANE_CLOUD_RESOLVE=1')
foreach ($source in @('terrain.vert', 'terrain_aa.vert', 'scene.frag', 'scene_aa.frag')) {
    Compile-Shader -Source $source -Output ("snow_" + $source + ".spv") -ExtraArguments @('-DNANE_SNOW_SURFACE=1')
    if ($source.EndsWith('.frag')) {
        $stem = [System.IO.Path]::GetFileNameWithoutExtension($source)
        Compile-Shader -Source $source -Output ("snow_" + $stem + "_sss.frag.spv") -ExtraArguments @('-DNANE_SNOW_SURFACE=1', '-DNANE_SSS_OUTPUT=1')
    }
}
Compile-Shader -Source 'octahedral_impostor.vert' -Output 'octahedral_aa.vert.spv' -ExtraArguments @('-DNANE_SSS_TEMPORAL=1')
Compile-Shader -Source 'octahedral_impostor.vert' -Output 'octahedral_depth.vert.spv' -ExtraArguments @('-DOCT_DEPTH=1')
Compile-Shader -Source 'octahedral_impostor.vert' -Output 'octahedral_point.vert.spv' -ExtraArguments @('-DOCT_DEPTH=1','-DOCT_POINT=1')
Compile-Shader -Source 'octahedral_impostor.vert' -Output 'octahedral_shadow.vert.spv' -ExtraArguments @('-DOCT_DEPTH=1','-DOCT_SHADOW=1')
Compile-Shader -Source 'octahedral_impostor.frag' -Output 'octahedral_depth.frag.spv' -ExtraArguments @('-DOCT_DEPTH=1')
Compile-Shader -Source 'octahedral_impostor.frag' -Output 'octahedral_sss.frag.spv' -ExtraArguments @('-DNANE_SSS_OUTPUT=1')
Compile-Shader -Source 'octahedral_impostor.frag' -Output 'octahedral_aa.frag.spv' -ExtraArguments @('-DNANE_SSS_TEMPORAL=1')
Compile-Shader -Source 'octahedral_impostor.frag' -Output 'octahedral_aa_sss.frag.spv' -ExtraArguments @('-DNANE_SSS_TEMPORAL=1','-DNANE_SSS_OUTPUT=1')
Compile-Shader -Source 'spom.vert' -Output 'spom_aa.vert.spv' -ExtraArguments @('-DNANE_SSS_TEMPORAL=1')
Compile-Shader -Source 'spom.vert' -Output 'spom_depth.vert.spv' -ExtraArguments @('-DNANE_SPOM_DEPTH=1')
Compile-Shader -Source 'spom.vert' -Output 'spom_shadow.vert.spv' -ExtraArguments @('-DNANE_SPOM_DEPTH=1','-DNANE_SPOM_SHADOW=1')
Compile-Shader -Source 'spom_depth.frag' -Output 'spom_shadow.frag.spv' -ExtraArguments @('-DNANE_SPOM_SHADOW=1')
Compile-Shader -Source 'spom.vert' -Output 'spom_point.vert.spv' -ExtraArguments @('-DNANE_SPOM_DEPTH=1','-DNANE_SPOM_POINT=1')
Compile-Shader -Source 'spom_depth.frag' -Output 'spom_point.frag.spv' -ExtraArguments @('-DNANE_SPOM_POINT=1')
Compile-Shader -Source 'spom_depth.frag' -Output 'spom_visibility.frag.spv' -ExtraArguments @('-DNANE_SPOM_VISIBILITY=1')
foreach ($stem in @('editor_model','editor_model_aa')) {
    $resolve = @('-DNANE_SPOM=1','-DNANE_SPOM_RESOLVE=1')
    Compile-Shader -Source "$stem.frag" -Output "resolve_spom_$stem.frag.spv" -ExtraArguments $resolve
    Compile-Shader -Source "$stem.frag" -Output "resolve_spom_${stem}_sss.frag.spv" -ExtraArguments ($resolve + '-DNANE_SSS_OUTPUT=1')
}
foreach ($source in @('editor_model.frag','editor_model_aa.frag','editor_model_transparent.frag',
                       'editor_model_aa_transparent.frag','editor_model_wboit.frag')) {
    Compile-Shader -Source $source -Output ("spom_" + $source + ".spv") -ExtraArguments @('-DNANE_SPOM=1')
    if ($source -ne 'editor_model_wboit.frag') {
        $stem = [System.IO.Path]::GetFileNameWithoutExtension($source)
        Compile-Shader -Source $source -Output ("spom_" + $stem + "_sss.frag.spv") -ExtraArguments @('-DNANE_SPOM=1','-DNANE_SSS_OUTPUT=1')
    }
}
Compile-Shader -Source 'editor_model.task' -Output 'editor_model.task.spv'
Compile-Shader -Source 'editor_model.vert' -Output 'editor_model_task.mesh.spv' -ExtraArguments @('-S','mesh','-DNANE_MESH_STAGE=1','-DNANE_TASK_PAYLOAD=1')
Compile-Shader -Source 'editor_model_aa.vert' -Output 'editor_model_aa_task.mesh.spv' -ExtraArguments @('-S','mesh','-DNANE_MESH_STAGE=1','-DNANE_TASK_PAYLOAD=1')
Compile-Shader -Source 'editor_model.vert' -Output 'editor_model.mesh.spv' -ExtraArguments @('-S','mesh','-DNANE_MESH_STAGE=1')
Compile-Shader -Source 'editor_model_aa.vert' -Output 'editor_model_aa.mesh.spv' -ExtraArguments @('-S','mesh','-DNANE_MESH_STAGE=1')
Compile-Shader -Source 'editor_model_depth.frag' -Output 'editor_model_depth_temporal.frag.spv' -ExtraArguments @('-DNANE_TEMPORAL_COVERAGE=1')
Compile-Shader -Source 'editor_model_depth.vert' -Output 'editor_model_depth_coverage.vert.spv' -ExtraArguments @('-DNANE_DEPTH_MATERIAL_COVERAGE=1')
$selection = @('-DNANE_SELECTION=1')
Compile-Shader -Source 'triangle_edges.vert' -Output 'selection.vert.spv' -ExtraArguments $selection
Compile-Shader -Source 'triangle_edges.vert' -Output 'selection_terrain.vert.spv' -ExtraArguments ($selection + '-DNANE_EDGE_TERRAIN=1')
Compile-Shader -Source 'editor_model_depth.vert' -Output 'selection_model.vert.spv' -ExtraArguments ($selection + '-DNANE_DEPTH_MATERIAL_COVERAGE=1')
Compile-Shader -Source 'editor_model_depth.frag' -Output 'selection_model.frag.spv' -ExtraArguments $selection
Compile-Shader -Source 'spom.vert' -Output 'selection_spom.vert.spv' -ExtraArguments ($selection + '-DNANE_SPOM_DEPTH=1')
Compile-Shader -Source 'spom_depth.frag' -Output 'selection_spom.frag.spv' -ExtraArguments $selection
foreach ($stage in @('vert', 'frag')) {
    Compile-Shader -Source "octahedral_impostor.$stage" -Output "selection_card.$stage.spv" -ExtraArguments ($selection + '-DOCT_DEPTH=1')
}
Compile-Shader -Source 'triangle_edges.vert' -Output 'triangle_edges_terrain.vert.spv' -ExtraArguments @('-DNANE_EDGE_TERRAIN=1')
Compile-Shader -Source 'triangle_edges.frag' -Output 'triangle_edges_plain.frag.spv' -ExtraArguments @('-DNANE_EDGE_PLAIN=1')
Compile-Shader -Source 'tonemap.frag' -Output 'tonemap_quad.frag.spv' -ExtraArguments @('-DNANE_QUAD=1')
Compile-Shader -Source 'cluster_select.comp' -Output 'cluster_select_shadow.comp.spv' -ExtraArguments @('-DNANE_CLUSTER_SHADOW=1')
Compile-Shader -Source 'scene_visibility.comp' -Output 'scene_visibility_binned.comp.spv' -ExtraArguments @('-DNANE_VISIBILITY_BINNED=1')
$subsurfaceGeometryShaders = @(
    'ocean.frag',
    'inland_water.frag',
    'cube.frag',
    'cube_aa.frag',
    'scene.frag',
    'scene_aa.frag',
    'editor_model.frag',
    'editor_model_aa.frag',
    'editor_model_transparent.frag',
    'editor_model_aa_transparent.frag',
    'sky.frag',
    'sky_aa.frag'
)
foreach ($shader in $subsurfaceGeometryShaders) {
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($shader)
    Compile-Shader `
        -Source $shader `
        -Output ($stem + '_sss.frag.spv') `
        -ExtraArguments @('-DNANE_SSS_OUTPUT=1')
}
Compile-Shader -Source 'ocean.frag' -Output 'ocean_aa.frag.spv' `
    -ExtraArguments @('-DNANE_SSS_TEMPORAL=1')
Compile-Shader -Source 'ocean.frag' -Output 'ocean_aa_sss.frag.spv' `
    -ExtraArguments @('-DNANE_SSS_TEMPORAL=1', '-DNANE_SSS_OUTPUT=1')
Compile-Shader -Source 'inland_water.vert' -Output 'inland_water_aa.vert.spv' -ExtraArguments @('-DNANE_SSS_TEMPORAL=1')
Compile-Shader -Source 'inland_water.frag' -Output 'inland_water_aa.frag.spv' `
    -ExtraArguments @('-DNANE_SSS_TEMPORAL=1')
Compile-Shader -Source 'inland_water.frag' -Output 'inland_water_aa_sss.frag.spv' `
    -ExtraArguments @('-DNANE_SSS_TEMPORAL=1', '-DNANE_SSS_OUTPUT=1')
$opaqueModelFragmentShaders = @(
    'editor_model.frag',
    'editor_model_aa.frag'
)
foreach ($shader in $opaqueModelFragmentShaders) {
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($shader)
    Compile-Shader `
        -Source $shader `
        -Output ($stem + '_opaque.frag.spv') `
        -ExtraArguments @('-DNANE_OPAQUE_EARLY_Z=1')
    Compile-Shader `
        -Source $shader `
        -Output ($stem + '_opaque_sss.frag.spv') `
        -ExtraArguments @('-DNANE_OPAQUE_EARLY_Z=1', '-DNANE_SSS_OUTPUT=1')
}
foreach ($shader in $opaqueModelFragmentShaders) {
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($shader)
    Compile-Shader `
        -Source $shader `
        -Output ($stem + '_equal.frag.spv') `
        -ExtraArguments @('-DNANE_EQUAL_EARLY_Z=1')
    Compile-Shader `
        -Source $shader `
        -Output ($stem + '_equal_sss.frag.spv') `
        -ExtraArguments @('-DNANE_EQUAL_EARLY_Z=1', '-DNANE_SSS_OUTPUT=1')
}
Compile-Shader `
    -Source 'subsurface_blur.frag' `
    -Output 'subsurface_blur_vertical.frag.spv' `
    -ExtraArguments @('-DNANE_SSS_VERTICAL=1')
Compile-Shader `
    -Source 'motion_blur.frag' `
    -Output 'motion_blur_scene.frag.spv' `
    -ExtraArguments @('-DNANE_MOTION_BLUR_RECONSTRUCTED=0')
Compile-Shader `
    -Source 'motion_blur.frag' `
    -Output 'motion_blur_reconstructed.frag.spv' `
    -ExtraArguments @('-DNANE_MOTION_BLUR_RECONSTRUCTED=1')
$smaaPresets = @(
    @("low", "SMAA_PRESET_LOW"),
    @("medium", "SMAA_PRESET_MEDIUM"),
    @("high", "SMAA_PRESET_HIGH"),
    @("ultra", "SMAA_PRESET_ULTRA")
)
foreach ($preset in $smaaPresets) {
    $quality = $preset[0]
    $define = "-D$($preset[1])=1"
    $sharedArguments = @("-I$smaaInclude", $define)
    Compile-Shader `
        -Source "smaa_edge.frag" `
        -Output "smaa_edge_$quality.frag.spv" `
        -ExtraArguments $sharedArguments
    Compile-Shader `
        -Source "smaa_edge.frag" `
        -Output "smaa_edge_blurred_$quality.frag.spv" `
        -ExtraArguments ($sharedArguments + '-DNANE_SMAA_BLURRED_SOURCE=1')
    Compile-Shader `
        -Source "smaa_blend.frag" `
        -Output "smaa_blend_$quality.frag.spv" `
        -ExtraArguments $sharedArguments
}
Compile-Shader `
    -Source "smaa_neighborhood.frag" `
    -Output "smaa_neighborhood.frag.spv" `
    -ExtraArguments @("-I$smaaInclude")
Compile-Shader `
    -Source "smaa_neighborhood.frag" `
    -Output "smaa_neighborhood_blurred.frag.spv" `
    -ExtraArguments @("-I$smaaInclude", '-DNANE_SMAA_BLURRED_SOURCE=1')
Compile-Shader `
    -Source "smaa_neighborhood_history.frag" `
    -Output "smaa_neighborhood_history.frag.spv" `
    -ExtraArguments @("-I$smaaInclude")

if (-not $spirvVal) {
    Write-Host "Standalone spirv-val was not found; glslang's integrated SPIR-V Tools validator was used."
}
Write-Host "All selected shaders compiled and validated for Vulkan 1.3 / SPIR-V 1.5."
