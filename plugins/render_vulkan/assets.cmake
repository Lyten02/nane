# Both executables share one output directory. A single dependency target
# prevents parallel post-build copy_directory commands from racing over the
# same shader and asset files.
set(NANE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
# copy_directory preserves retired binaries in existing build trees.
file(GLOB NANE_RETIRED_SHADOW_SHADERS LIST_DIRECTORIES false
    "${NANE_RUNTIME_OUTPUT_DIRECTORY}/shaders/*_rt.frag.spv"
    "${NANE_RUNTIME_OUTPUT_DIRECTORY}/shaders/voxel_light_rt.comp.spv")
if(NANE_RETIRED_SHADOW_SHADERS)
    file(REMOVE ${NANE_RETIRED_SHADOW_SHADERS})
endif()
add_custom_target(nane_runtime_assets
    COMMAND "${CMAKE_COMMAND}" -E make_directory
            "${NANE_RUNTIME_OUTPUT_DIRECTORY}/shaders"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${NANE_ENGINE_SOURCE}/shaders/spv"
            "${NANE_RUNTIME_OUTPUT_DIRECTORY}/shaders"
    COMMAND "${CMAKE_COMMAND}" -E make_directory
            "${NANE_RUNTIME_OUTPUT_DIRECTORY}/assets"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${NANE_ENGINE_SOURCE}/assets"
            "${NANE_RUNTIME_OUTPUT_DIRECTORY}/assets"
    COMMAND "${CMAKE_COMMAND}" -E make_directory
            "${NANE_RUNTIME_OUTPUT_DIRECTORY}/LICENSES"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${NANE_ENGINE_SOURCE}/LICENSES"
            "${NANE_RUNTIME_OUTPUT_DIRECTORY}/LICENSES"
    COMMENT "Copying shared SPIR-V shaders, assets, and licenses"
)
if(NANE_HAS_FSR3)
    add_dependencies(nane_runtime_assets nane_fidelityfx_runtime)
endif()

file(GLOB shader_files CONFIGURE_DEPENDS RELATIVE "${NANE_ENGINE_SOURCE}/shaders/spv" "${NANE_ENGINE_SOURCE}/shaders/spv/*.spv")
list(TRANSFORM shader_files PREPEND "shaders/")
set(libraries "")
if(NANE_HAS_FSR3)
    list(APPEND libraries amd_fidelityfx_vk.dll)
endif()
nane_render_manifest(vulkan FILES ${shader_files} assets/sky_clouds.png
    assets/smaa/AreaTexRG8.dds assets/smaa/SearchTexR8.dds LIBRARIES ${libraries})
