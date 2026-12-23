cmake_minimum_required(VERSION 3.22)

project(nane VERSION 0.1.18 LANGUAGES C CXX)

include(FetchContent)
include(ExternalProject)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(UNIX AND NOT APPLE)
    # Match the Windows layout: shared libraries sit beside the executables in
    # bin/ (launcher attach, project bundles) and resolve through $ORIGIN.
    set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
    set(CMAKE_BUILD_RPATH "$ORIGIN")
    set(CMAKE_INSTALL_RPATH "$ORIGIN")
    # Static dependencies (meshoptimizer, OpenEXR, ...) link into libnane_engine.so.
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

option(
    NANE_ENABLE_VALIDATION
    "Force Vulkan validation on by default in every build configuration"
    OFF
)
option(NANE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

include(cmake/NaneHost.cmake)

option(NANE_COMPACT_DEBUG "Use full Debug links to avoid storing incremental linker databases" OFF)
if(MSVC AND NANE_COMPACT_DEBUG)
    add_link_options("$<$<CONFIG:Debug>:/INCREMENTAL:NO>")
endif()
if(MSVC AND CMAKE_CXX_FLAGS MATCHES "/fsanitize=address")
    add_link_options(/INCREMENTAL:NO)
endif()

set(NANE_ENGINE_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}")
set(NANE_RENDER_PROVIDER "vulkan" CACHE STRING "Scene rendering provider (vulkan, OFF, or a CMake project directory)")
include(cmake/NaneModules.cmake)
nane_resolve_module(content)
nane_resolve_module(scene content)
nane_resolve_module(physics scene)
nane_resolve_module(audio_content)
nane_resolve_module(audio audio_content)
nane_resolve_module(gameplay physics audio_content)
nane_resolve_module(authoring gameplay)

# A render provider consumes the scene and its assets independently of the simulation.
if(NOT NANE_HAS_scene)
    set(NANE_RENDER_PROVIDER OFF)
endif()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
option(NANE_SHARED_SDL "Use one SDL3 DLL per engine configuration" ON)
set(SDL_SHARED ${NANE_SHARED_SDL} CACHE BOOL "" FORCE)
if(NANE_SHARED_SDL)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
else()
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
endif()
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_DIALOG OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_HAPTIC OFF CACHE BOOL "" FORCE)
set(SDL_JOYSTICK OFF CACHE BOOL "" FORCE)
set(SDL_RENDER OFF CACHE BOOL "" FORCE)
set(SDL_SENSOR OFF CACHE BOOL "" FORCE)
set(SDL_TRAY OFF CACHE BOOL "" FORCE)

set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_FBX_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_OBJ_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_GLTF_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_COLLADA_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_PLY_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_STL_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_3DS_IMPORTER ON CACHE BOOL "" FORCE)
set(ASSIMP_NO_EXPORT ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ZLIB ON CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(ASSIMP_INSTALL OFF CACHE BOOL "" FORCE)
set(ASSIMP_INSTALL_PDB OFF CACHE BOOL "" FORCE)
set(ASSIMP_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(ASSIMP_BUILD_USE_CCACHE OFF CACHE BOOL "" FORCE)
set(ASSIMP_IGNORE_GIT_HASH ON CACHE BOOL "" FORCE)

set(OPENEXR_INSTALL OFF CACHE BOOL "" FORCE)
set(OPENEXR_INSTALL_TOOLS OFF CACHE BOOL "" FORCE)
set(OPENEXR_INSTALL_DEVELOPER_TOOLS OFF CACHE BOOL "" FORCE)
set(OPENEXR_INSTALL_PKG_CONFIG OFF CACHE BOOL "" FORCE)
set(OPENEXR_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(OPENEXR_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(OPENEXR_BUILD_PYTHON OFF CACHE BOOL "" FORCE)
set(OPENEXR_BUILD_OSS_FUZZ OFF CACHE BOOL "" FORCE)
set(OPENEXR_TEST_LIBRARIES OFF CACHE BOOL "" FORCE)
set(OPENEXR_TEST_TOOLS OFF CACHE BOOL "" FORCE)
set(OPENEXR_FORCE_INTERNAL_IMATH ON CACHE BOOL "" FORCE)
# Vendored codecs keep libnane_engine free of host-specific runtime libraries.
set(OPENEXR_FORCE_INTERNAL_DEFLATE ON CACHE BOOL "" FORCE)
set(OPENEXR_FORCE_INTERNAL_OPENJPH ON CACHE BOOL "" FORCE)
set(IMATH_INSTALL OFF CACHE BOOL "" FORCE)
set(IMATH_INSTALL_PKG_CONFIG OFF CACHE BOOL "" FORCE)

include(cmake/NaneDependencies.cmake)
set(GLM_BUILD_LIBRARY OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_DEMO OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_GLTFPACK OFF CACHE BOOL "" FORCE)
set(MESHOPT_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# The SDK reads the include roots from the same configuration as its engine DLL.
nane_dependency(glm)
add_subdirectory("${glm_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/glm-build" EXCLUDE_FROM_ALL)
nane_dependency(nlohmann_json FILES include LICENSE.MIT)
if(NOT TARGET nlohmann_json::nlohmann_json)
    add_library(nane_json_headers INTERFACE)
    target_include_directories(nane_json_headers SYSTEM INTERFACE "${nlohmann_json_SOURCE_DIR}/include")
    add_library(nlohmann_json::nlohmann_json ALIAS nane_json_headers)
endif()
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/nane_sdk_includes.txt" CONTENT
    "@glm_SOURCE_DIR@\n@nlohmann_json_SOURCE_DIR@/include\n" @ONLY)

if(NANE_MODULE_AUTHORING STREQUAL "builtin" AND NANE_HAS_authoring)
    nane_dependency(assimp EXCLUDE test)
    add_subdirectory("${assimp_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/assimp-build" EXCLUDE_FROM_ALL)
endif()
if(NANE_HAS_content)
    nane_dependency(meshoptimizer)
    add_subdirectory("${meshoptimizer_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/meshoptimizer-build" EXCLUDE_FROM_ALL)
    nane_dependency(stb_image RAW contrib/stb/stb_image.h)
endif()
if(NANE_MODULE_CONTENT STREQUAL "builtin")
    nane_dependency(imath)
    FetchContent_Declare(Imath SOURCE_DIR "${imath_SOURCE_DIR}")
    nane_dependency(openexr EXCLUDE src/test/OpenEXRFuzzTest/oss-fuzz)
    set(openexr_BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/openexr-build")
    add_subdirectory("${openexr_SOURCE_DIR}" "${openexr_BINARY_DIR}" EXCLUDE_FROM_ALL)
    nane_dependency(bcdec FILES bcdec.h LICENSE)
    nane_dependency(bc7enc_rdo FILES bc7enc.cpp bc7enc.h LICENSE)
endif()
if(NANE_RENDER_PROVIDER)
    nane_dependency(sdl3)
    add_subdirectory("${sdl3_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/sdl3-build" EXCLUDE_FROM_ALL)
    if(TARGET SDL3-shared)
        set_target_properties(SDL3-shared PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    endif()
endif()
if(NANE_RENDER_PROVIDER AND NANE_HAS_authoring)
    nane_dependency(dearimgui)
    nane_dependency(imguizmo)
endif()
if(NANE_MODULE_AUDIO_CONTENT STREQUAL "builtin" OR (NANE_HAS_audio AND NANE_MODULE_AUDIO STREQUAL "builtin"))
    nane_dependency(miniaudio FILES miniaudio.h extras/stb_vorbis.c LICENSE)
endif()

if(NANE_RENDER_PROVIDER AND NANE_HAS_authoring)
    add_library(nane_imgui STATIC
        "${dearimgui_SOURCE_DIR}/imgui.cpp"
        "${dearimgui_SOURCE_DIR}/imgui_draw.cpp"
        "${dearimgui_SOURCE_DIR}/imgui_tables.cpp"
        "${dearimgui_SOURCE_DIR}/imgui_widgets.cpp"
        "${dearimgui_SOURCE_DIR}/backends/imgui_impl_sdl3.cpp"
        "${imguizmo_SOURCE_DIR}/src/ImGuizmo.cpp"
    )
    target_include_directories(nane_imgui PUBLIC
        "${dearimgui_SOURCE_DIR}"
        "${dearimgui_SOURCE_DIR}/backends"
        "${imguizmo_SOURCE_DIR}/src"
    )
    target_link_libraries(nane_imgui PUBLIC SDL3::SDL3)
endif()

find_package(Threads REQUIRED)

if(NANE_MODULE_CONTENT STREQUAL "builtin")
    add_library(nane_bc7enc STATIC
        "${bc7enc_rdo_SOURCE_DIR}/bc7enc.cpp"
    )
    target_include_directories(nane_bc7enc SYSTEM PUBLIC
        "${bc7enc_rdo_SOURCE_DIR}"
    )
    set_source_files_properties(
        "${bc7enc_rdo_SOURCE_DIR}/bc7enc.cpp"
        PROPERTIES COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>"
    )
endif()

add_library(nane_engine SHARED src/job_system.cpp src/crash_log.cpp)
add_library(nane::engine ALIAS nane_engine)
target_compile_features(nane_engine PUBLIC cxx_std_23)
set_target_properties(nane_engine PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    WINDOWS_EXPORT_ALL_SYMBOLS ON
    OUTPUT_NAME "nane_engine"
    DEBUG_POSTFIX "d"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
)
if(NOT WIN32)
    # Executables and project bundles expect the engine beside them, as on Windows.
    set_target_properties(nane_engine PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()
target_include_directories(nane_engine PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_compile_definitions(nane_engine
    PUBLIC
        GLM_FORCE_DEPTH_ZERO_TO_ONE
        GLM_FORCE_RADIANS
    PRIVATE
        "NANE_VALIDATION_DEFAULT=$<IF:$<OR:$<BOOL:${NANE_ENABLE_VALIDATION}>,$<CONFIG:Debug>>,1,0>"
)
target_link_libraries(nane_engine
    PUBLIC
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
)
if(WIN32)
    target_link_libraries(nane_engine PRIVATE shell32 dbghelp)
elseif(UNIX AND NOT APPLE)
    target_link_libraries(nane_engine PRIVATE m dl)
endif()
if(MSVC)
    target_compile_options(nane_engine PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W4;/permissive-;/Zc:preprocessor;/GR-;/EHsc>
    )
    if(NANE_WARNINGS_AS_ERRORS)
        target_compile_options(nane_engine PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/WX>
        )
    endif()
else()
    target_compile_options(nane_engine PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:-Wall;-Wextra;-Wpedantic;-Wconversion;-Wshadow;-fno-rtti>
    )
    if(NANE_WARNINGS_AS_ERRORS)
        target_compile_options(nane_engine PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-Werror>
        )
    endif()
endif()

if(NANE_HAS_content)
    add_library(nane_stb INTERFACE)
    target_include_directories(nane_stb SYSTEM INTERFACE "${stb_image_SOURCE_DIR}")
endif()
foreach(module IN ITEMS content scene physics audio_content audio gameplay authoring)
    if(NANE_HAS_${module})
        add_subdirectory("${NANE_SOURCE_${module}}" "modules/${module}")
    endif()
endforeach()

if(NANE_HAS_audio_content AND NOT NANE_HAS_audio)
    target_sources(nane_engine PRIVATE modules/audio_disabled/audio_engine.cpp)
endif()

if(MSVC)
    # CMake's automatic DLL exporter checks input timestamps. Restoring an
    # optional module can reintroduce older objects without updating exports.def.
    get_target_property(engine_sources nane_engine SOURCES)
    string(SHA256 source_list_hash "${engine_sources}")
    set(module_def "${CMAKE_CURRENT_BINARY_DIR}/generated/nane_engine_modules.def")
    file(CONFIGURE OUTPUT "${module_def}" CONTENT "; @source_list_hash@\nEXPORTS\n" @ONLY)
    target_sources(nane_engine PRIVATE "${module_def}")
endif()

if(NANE_RENDER_PROVIDER)
    add_library(nane_window_icon STATIC src/window_icon_sdl.cpp)
    target_link_libraries(nane_window_icon PUBLIC nane_engine SDL3::SDL3)
    nane_apply_cxx_warning_flags(nane_window_icon)
endif()

if(NANE_HAS_authoring)
    if(NOT TARGET nane_asset_import)
        message(FATAL_ERROR "The authoring module must supply the nane_asset_import library")
    endif()

    # Project preparation scripts use this tool from a normal Windows build.
    add_executable(nane_open_level tools/open_level_generator.cpp)
    target_link_libraries(nane_open_level PRIVATE nane_engine)
    set_target_properties(nane_open_level PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    nane_apply_cxx_warning_flags(nane_open_level)

    add_executable(nane_asset_lod_cooker
        tools/asset_lod_cooker.cpp
        tools/spherical_impostor_baker.cpp
        tools/octahedral_impostor_baker.cpp
    )
    target_link_libraries(nane_asset_lod_cooker PRIVATE
        nane_engine meshoptimizer nlohmann_json::nlohmann_json)
    set_target_properties(nane_asset_lod_cooker PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    nane_apply_cxx_warning_flags(nane_asset_lod_cooker)

    add_executable(nane_content_cooker
        tools/nane_content_cooker.cpp
    )
    target_link_libraries(nane_content_cooker PRIVATE
        nane_engine
        nane_asset_import
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_content_cooker PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    if(MSVC)
        target_compile_options(nane_content_cooker PRIVATE
            /W4 /permissive- /Zc:preprocessor /GR- /EHsc
        )
        if(NANE_WARNINGS_AS_ERRORS)
            target_compile_options(nane_content_cooker PRIVATE /WX)
        endif()
    else()
        target_compile_options(nane_content_cooker PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wshadow -fno-rtti
        )
        if(NANE_WARNINGS_AS_ERRORS)
            target_compile_options(nane_content_cooker PRIVATE -Werror)
        endif()
    endif()
endif()

include(cmake/NaneRenderRuntime.cmake)
if(NANE_RENDER_PROVIDER STREQUAL "vulkan")
    add_subdirectory(plugins/render_vulkan)
elseif(NANE_RENDER_PROVIDER)
    add_subdirectory("${NANE_RENDER_PROVIDER}" plugins/external_renderer)
endif()

if(NANE_HAS_gameplay)
    include(cmake/NaneFramePlugins.cmake)
    nane_build_frame_plugins()
    if(WIN32)
        include(cmake/NaneStandardPlugins.cmake)
        file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/bin/nane-plugin-host.json"
            CONTENT "{\"abi\":1,\"services\":2,\"standard\":true,\"version\":\"${PROJECT_VERSION}\"}\n")
        foreach(header IN ITEMS nane_services.h nane_editor_panels.h nane_physics.h nane_weather.hpp nane_snow_cover.hpp ocean_settings.hpp nane_vegetation.h nane_landscape.h)
            configure_file(src/${header} "${CMAKE_BINARY_DIR}/bin/${header}" COPYONLY)
        endforeach()
        configure_file(src/nane_plugin.h "${CMAKE_BINARY_DIR}/bin/nane_plugin.h" COPYONLY)
    endif()
endif()

if(NANE_HAS_gameplay AND (NOT NANE_RENDER_PROVIDER OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    add_executable(nane_headless src/headless_main.cpp)
    target_link_libraries(nane_headless PRIVATE nane::engine nane_frame_plugins)
    nane_apply_cxx_warning_flags(nane_headless)
    set_target_properties(nane_headless PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

if(NANE_RENDER_PROVIDER)
    if(NOT TARGET nane::render OR NOT TARGET nane_runtime_assets)
        message(FATAL_ERROR "A renderer must supply nane::render and nane_runtime_assets")
    endif()
    if(NANE_HAS_authoring AND TARGET nane::render_gui)
        find_package(NaneUiKit 1.1 CONFIG QUIET HINTS "${CMAKE_CURRENT_SOURCE_DIR}/../nane-ui-kit")
        if(NOT NaneUiKit_FOUND)
            include(FetchContent)
            if(POLICY CMP0135)
                cmake_policy(SET CMP0135 NEW)
            endif()
            # Nane UI Kit 1.1.0 for standalone checkouts and older SDKs.
            FetchContent_Declare(nane_ui_kit
                URL https://codeload.github.com/nan-engine/nane-ui-kit/tar.gz/2790c70c5730597f67d848c2c367199ac4b3575a
                URL_HASH SHA256=49fc276db6aaf98b068958762161337b1eb104ae363d21dcd385a6c416a60d7b)
            FetchContent_MakeAvailable(nane_ui_kit)
            set(NaneUiKit_DIR "${nane_ui_kit_SOURCE_DIR}")
            find_package(NaneUiKit 1.1 CONFIG REQUIRED NO_DEFAULT_PATH)
        endif()
        add_library(nane_studio STATIC)
        target_link_libraries(nane_studio PRIVATE nane::ui_kit)
        target_include_directories(nane_studio PUBLIC "${NaneUiKit_DIR}/include")
        if(WIN32)
            target_sources(nane_studio PRIVATE src/plugin_manager.cpp src/plugin_panel.cpp)
        endif()
        target_link_libraries(nane_studio PUBLIC nane::render_gui nane_window_icon)
        nane_apply_cxx_warning_flags(nane_studio)
        add_library(nane::studio ALIAS nane_studio)
    elseif(NANE_HAS_authoring)
        message(STATUS "Renderer has no GUI adapter; omitting the editor and graphical tools")
    endif()

    if(NANE_HAS_gameplay)
        set(game_sources src/main.cpp src/application.cpp src/mcp_server.cpp)
        if(WIN32 AND CMAKE_BUILD_TYPE STREQUAL "Release")
            # Project executables must not freeze the statically linked renderer.
            # Keep the entry point and the render backend in the selected build.
            add_executable(nane src/game_bootstrap.cpp resources/nane.rc)
            add_library(nane_game_host SHARED ${game_sources})
            nane_configure_host(nane_game_host)
            target_compile_definitions(nane_game_host PRIVATE NANE_GAME_HOST_DLL=1)
            add_dependencies(nane nane_game_host)
            set(game_host nane_game_host)
        else()
            add_executable(nane ${game_sources} resources/nane.rc)
            set(game_host nane)
        endif()
        nane_configure_host(nane)
        if(MSVC)
            set_target_properties(nane PROPERTIES WIN32_EXECUTABLE TRUE)
            target_link_options(nane PRIVATE /ENTRY:mainCRTStartup)
        endif()
        target_compile_definitions(${game_host} PRIVATE NANE_GAME_RUNTIME_ONLY=1)
        target_link_libraries(${game_host} PRIVATE nane::render nane_frame_plugins nane_window_icon)
        if(WIN32)
            target_link_libraries(${game_host} PRIVATE shell32)
        endif()
        add_custom_target(Shipping DEPENDS nane)
    endif()
    if(TARGET nane::studio)
        add_executable(nane_editor src/editor_main.cpp src/editor_application.cpp src/editor_ui.cpp src/editor_workspace.cpp src/editor_thumbnails.cpp
            src/world_surface.cpp src/mcp_server.cpp src/editor_agents.cpp src/editor_agent_pipe.cpp resources/nane_editor.rc)
        nane_configure_host(nane_editor)
        if(MSVC)
            set_target_properties(nane_editor PROPERTIES WIN32_EXECUTABLE TRUE)
            target_link_options(nane_editor PRIVATE /ENTRY:mainCRTStartup)
        endif()
        target_link_libraries(nane_editor PRIVATE nane::studio nane_frame_plugins nane_asset_import)
        if(WIN32)
            target_link_libraries(nane_editor PRIVATE shell32 advapi32)
        endif()
        if(TARGET nane_plugin_team)
            include(plugins/team/hosts.cmake)
        endif()
        option(NANE_EDITOR_WHITEBOX "Build the White Box level prototyping plugin" ON)
        if(NANE_EDITOR_WHITEBOX)
            add_subdirectory(plugins/white_box)
            target_link_libraries(nane_editor PRIVATE nane_white_box)
        endif()
        add_executable(nane_icon_tool src/icon_tool_main.cpp src/icon_tool_application.cpp resources/nane_icon_tool.rc)
        nane_configure_host(nane_icon_tool)
        target_link_libraries(nane_icon_tool PRIVATE nane::studio)
        if(WIN32)
            target_link_libraries(nane_icon_tool PRIVATE shell32)
        endif()
        if(MSVC AND NANE_RENDER_PROVIDER STREQUAL "vulkan" AND NANE_SHARED_SDL)
            include(cmake/NaneToolsInstall.cmake)
        endif()
    endif()
endif()

if(WIN32)
    add_custom_target(nane_clang_tidy
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/analyze_windows.ps1"
            -Tool ClangTidy -BuildTree "${CMAKE_BINARY_DIR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        USES_TERMINAL VERBATIM)
    add_custom_target(nane_msvc_analyze
        COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass -File
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/analyze_windows.ps1"
            -Tool MSVC -BuildTree "${CMAKE_BINARY_DIR}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        USES_TERMINAL VERBATIM)
endif()
if(TARGET nane)
    add_dependencies(nane nane_runtime_assets)
endif()
if(TARGET nane_editor)
    add_dependencies(nane_editor nane_runtime_assets)
    add_dependencies(nane_icon_tool nane_runtime_assets)
endif()

if(PROJECT_IS_TOP_LEVEL)
    include(CTest)
    if(BUILD_TESTING)
        include(cmake/EngineTests.cmake)
    endif()
endif()
include(cmake/NaneBinaryRelease.cmake)
