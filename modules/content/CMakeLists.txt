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
