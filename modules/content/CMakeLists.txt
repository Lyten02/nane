target_sources(nane_engine PRIVATE
    asset_pak.cpp
    asset_preparation.cpp
    content_manifest.cpp
    cooked_model_asset.cpp
    cooked_texture_asset.cpp
    texture_compression.cpp
    builtin_icons.rc
    icon_system.cpp
    model_lod.cpp
    png_encoder.cpp
    skeletal_animation.cpp
    motion_matching.cpp
)

target_include_directories(nane_engine SYSTEM PRIVATE
    "${bcdec_SOURCE_DIR}" "${openexr_SOURCE_DIR}/src/lib/OpenEXR"
    "${openexr_BINARY_DIR}/src/lib/OpenEXR" "${openexr_BINARY_DIR}/cmake")
target_link_libraries(nane_engine PRIVATE OpenEXR::OpenEXR meshoptimizer nane_bc7enc nane_stb)

set(icon_dir "${NANE_ENGINE_SOURCE}/branding/icons")
set(builtin_icons
    "${icon_dir}/nane.ico"
    "${icon_dir}/nane-editor.ico"
    "${icon_dir}/nane-project.ico"
    "${icon_dir}/nane-project-manager.ico"
    "${icon_dir}/nane-icon-tool.ico"
    "${icon_dir}/nane-character-studio.ico"
    "${icon_dir}/nane-vegetation-studio.ico"
)
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/builtin_icons.rc" TARGET_DIRECTORY nane_engine PROPERTIES
    INCLUDE_DIRECTORIES "${icon_dir}"
    OBJECT_DEPENDS "${builtin_icons}")
if(NOT WIN32)
    # Resource scripts are Windows-only; embed the same icons as C++ arrays.
    set(embedded_icons "${CMAKE_CURRENT_BINARY_DIR}/generated/builtin_icons.cpp")
    list(JOIN builtin_icons "|" builtin_icon_inputs)
    add_custom_command(OUTPUT "${embedded_icons}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUTS=${builtin_icon_inputs}" "-DOUTPUT=${embedded_icons}"
                -P "${NANE_ENGINE_SOURCE}/cmake/embed_builtin_icons.cmake"
        DEPENDS ${builtin_icons} "${NANE_ENGINE_SOURCE}/cmake/embed_builtin_icons.cmake"
        VERBATIM)
    add_custom_target(nane_builtin_icons DEPENDS "${embedded_icons}")
    add_dependencies(nane_engine nane_builtin_icons)
    target_sources(nane_engine PRIVATE "${embedded_icons}")
endif()
