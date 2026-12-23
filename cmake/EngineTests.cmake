if(TARGET nane_editor)
    add_executable(nane_editor_ui_kit_tests tests/editor_ui_kit_tests.cpp src/editor_thumbnails.cpp)
    target_link_libraries(nane_editor_ui_kit_tests PRIVATE nane::studio)
    set_target_properties(nane_editor_ui_kit_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
    nane_apply_cxx_warning_flags(nane_editor_ui_kit_tests)
    add_test(NAME nane_editor_ui_kit_tests COMMAND nane_editor_ui_kit_tests "${CMAKE_CURRENT_SOURCE_DIR}/assets/validation")

    add_executable(nane_editor_workspace_tests tests/editor_workspace_tests.cpp src/editor_workspace.cpp)
    target_include_directories(nane_editor_workspace_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(nane_editor_workspace_tests PRIVATE nane_imgui)
    set_target_properties(nane_editor_workspace_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_editor_workspace_tests)
    add_test(NAME nane_editor_workspace_tests COMMAND nane_editor_workspace_tests)
endif()

if(TARGET nane_headless AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_test(NAME nane_headless_smoke
        COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tests/headless_smoke.sh" "$<TARGET_FILE:nane_headless>")
    set_tests_properties(nane_headless_smoke PROPERTIES TIMEOUT 30)
endif()

if(NANE_HAS_physics)
    add_executable(nane_gameplay_tests tests/gameplay_tests.cpp)
    target_link_libraries(nane_gameplay_tests PRIVATE nane_engine glm::glm)
    set_target_properties(nane_gameplay_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_gameplay_tests)
    add_test(NAME nane_gameplay_tests COMMAND nane_gameplay_tests)
endif()

if(NANE_HAS_gameplay AND NANE_HAS_audio)
    add_executable(nane_audio_input_tests tests/audio_input_tests.cpp)
    target_link_libraries(nane_audio_input_tests PRIVATE
        nane_engine
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_audio_input_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_audio_input_tests)
    add_test(NAME nane_audio_input_tests COMMAND nane_audio_input_tests)
endif()

add_executable(nane_fog_tests tests/fog_tests.cpp)
target_include_directories(nane_fog_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_target_properties(nane_fog_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
nane_apply_cxx_warning_flags(nane_fog_tests)
add_test(NAME nane_fog_tests COMMAND nane_fog_tests)

add_executable(nane_packed_model_vertex_tests tests/packed_model_vertex_tests.cpp)
target_include_directories(nane_packed_model_vertex_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(nane_packed_model_vertex_tests PRIVATE glm::glm)
set_target_properties(nane_packed_model_vertex_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
nane_apply_cxx_warning_flags(nane_packed_model_vertex_tests)
add_test(NAME nane_packed_model_vertex_tests COMMAND nane_packed_model_vertex_tests)

add_executable(nane_gpu_grass_tests tests/gpu_grass_tests.cpp)
target_include_directories(nane_gpu_grass_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(nane_gpu_grass_tests PRIVATE glm::glm)
set_target_properties(nane_gpu_grass_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
nane_apply_cxx_warning_flags(nane_gpu_grass_tests)
add_test(NAME nane_gpu_grass_tests COMMAND nane_gpu_grass_tests)

add_executable(nane_exposure_tests tests/exposure_tests.cpp)
target_include_directories(nane_exposure_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_target_properties(nane_exposure_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
nane_apply_cxx_warning_flags(nane_exposure_tests)
add_test(NAME nane_exposure_tests COMMAND nane_exposure_tests)

add_executable(nane_lod_transition_tests tests/lod_transition_tests.cpp)
target_include_directories(nane_lod_transition_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
set_target_properties(nane_lod_transition_tests PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
nane_apply_cxx_warning_flags(nane_lod_transition_tests)
add_test(NAME nane_lod_transition_tests COMMAND nane_lod_transition_tests)

if(NANE_HAS_scene)
    add_executable(nane_lighting_tests tests/lighting_tests.cpp)
    target_link_libraries(nane_lighting_tests PRIVATE nane_engine glm::glm)
    set_target_properties(nane_lighting_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_lighting_tests)
    add_test(NAME nane_lighting_tests COMMAND nane_lighting_tests)
endif()

if(NANE_HAS_physics)
    add_executable(nane_runtime_tests tests/runtime_scene_tests.cpp)
    target_link_libraries(nane_runtime_tests PRIVATE nane_engine glm::glm meshoptimizer Threads::Threads)
    set_target_properties(nane_runtime_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_runtime_tests)
    add_test(NAME nane_runtime_tests COMMAND nane_runtime_tests)
endif()

if(NANE_HAS_authoring)
    add_executable(nane_core_tests tests/core_tests.cpp)
    target_compile_definitions(nane_core_tests PRIVATE NANE_VALIDATION_DEFAULT=0)
    target_link_libraries(
        nane_core_tests PRIVATE
        nane_engine
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_core_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_core_tests)
    add_test(NAME nane_core_tests COMMAND nane_core_tests)
endif()

if(NANE_HAS_authoring)
    add_executable(nane_asset_import_tests
        src/world_surface.cpp
        tests/asset_import_tests.cpp
    )
    target_link_libraries(
        nane_asset_import_tests PRIVATE
        nane_engine
        nane_asset_import
        nlohmann_json::nlohmann_json
    )
    set_target_properties(nane_asset_import_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_asset_import_tests)
    add_test(
        NAME nane_asset_import_tests
        COMMAND nane_asset_import_tests
    )
    if(UNIX)
        # WSL can inherit Windows TEMP paths on DrvFs, whose renameat2
        # implementation does not support RENAME_NOREPLACE. Exercise the
        # Linux atomic publication path on the native temporary filesystem.
        set_tests_properties(nane_asset_import_tests PROPERTIES
            ENVIRONMENT "TMPDIR=/tmp;TMP=/tmp;TEMP=/tmp"
        )
    endif()
endif()

if(NANE_HAS_content)
    add_executable(nane_cooked_model_asset_tests
        tests/cooked_model_asset_tests.cpp
    )
    target_link_libraries(
        nane_cooked_model_asset_tests PRIVATE
        nane_engine
        nlohmann_json::nlohmann_json
    )
    set_target_properties(nane_cooked_model_asset_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_cooked_model_asset_tests)
    add_test(
        NAME nane_cooked_model_asset_tests
        COMMAND nane_cooked_model_asset_tests
    )
    if(UNIX)
        set_tests_properties(nane_cooked_model_asset_tests PROPERTIES
            ENVIRONMENT "TMPDIR=/tmp;TMP=/tmp;TEMP=/tmp"
        )
    endif()
endif()

if(NANE_HAS_content AND TARGET OpenEXR::OpenEXR)
    add_executable(nane_cooked_texture_asset_tests
        tests/cooked_texture_asset_tests.cpp
    )
    target_include_directories(
        nane_cooked_texture_asset_tests SYSTEM PRIVATE
        "${openexr_SOURCE_DIR}/src/lib/OpenEXR"
        "${openexr_BINARY_DIR}/src/lib/OpenEXR"
        "${openexr_BINARY_DIR}/cmake"
    )
    target_link_libraries(
        nane_cooked_texture_asset_tests PRIVATE
        nane_engine
        OpenEXR::OpenEXR
        nlohmann_json::nlohmann_json
    )
    set_target_properties(nane_cooked_texture_asset_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_cooked_texture_asset_tests)
    add_test(
        NAME nane_cooked_texture_asset_tests
        COMMAND nane_cooked_texture_asset_tests
    )
    if(UNIX)
        set_tests_properties(nane_cooked_texture_asset_tests PROPERTIES
            ENVIRONMENT "TMPDIR=/tmp;TMP=/tmp;TEMP=/tmp"
        )
    endif()
endif()

if(TARGET nane_editor)
    add_executable(nane_project_tests tests/project_tests.cpp)
    target_compile_definitions(nane_project_tests PRIVATE
        NANE_VALIDATION_DEFAULT=0
        "NANE_TEST_ENGINE_ROOT=\"${CMAKE_CURRENT_SOURCE_DIR}\""
    )
    target_link_libraries(
        nane_project_tests PRIVATE
        nane_engine
        nane_window_icon
        SDL3::SDL3
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_project_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    if(WIN32)
        target_link_libraries(nane_project_tests PRIVATE shell32)
    endif()
    nane_apply_cxx_warning_flags(nane_project_tests)
    add_test(NAME nane_project_tests COMMAND nane_project_tests)
endif()

if(NANE_HAS_authoring)
    add_executable(nane_animation_gameplay_tests tests/animation_gameplay_tests.cpp)
    target_link_libraries(nane_animation_gameplay_tests PRIVATE
        nane_engine
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_animation_gameplay_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_animation_gameplay_tests)
    add_test(NAME nane_animation_gameplay_tests COMMAND nane_animation_gameplay_tests)
endif()

if(NANE_HAS_authoring)
    add_executable(nane_sequencer_camera_tests tests/sequencer_camera_tests.cpp)
    target_link_libraries(nane_sequencer_camera_tests PRIVATE
        nane_engine
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_sequencer_camera_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    nane_apply_cxx_warning_flags(nane_sequencer_camera_tests)
    add_test(NAME nane_sequencer_camera_tests COMMAND nane_sequencer_camera_tests)
endif()

if(TARGET nane)
    add_executable(nane_navigation_ai_tests tests/navigation_ai_tests.cpp)
    target_link_libraries(nane_navigation_ai_tests PRIVATE
        nane_engine
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_navigation_ai_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    if(WIN32)
        target_link_libraries(nane_navigation_ai_tests PRIVATE shell32)
    endif()
    add_dependencies(nane_navigation_ai_tests nane nane_runtime_assets)
    nane_apply_cxx_warning_flags(nane_navigation_ai_tests)
    add_test(NAME nane_navigation_ai_tests COMMAND nane_navigation_ai_tests)
endif()

if(NANE_HAS_authoring)
    add_executable(nane_engine_gameplay_api_tests tests/engine_gameplay_api_tests.cpp)
    target_compile_definitions(nane_engine_gameplay_api_tests PRIVATE
        NANE_EDITOR_ENABLED=0
        "NANE_CONTENT_COOKER_BIN=\"$<TARGET_FILE:nane_content_cooker>\""
    )
    target_link_libraries(nane_engine_gameplay_api_tests PRIVATE
        nane_engine
        nane_asset_import
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_engine_gameplay_api_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    add_dependencies(nane_engine_gameplay_api_tests nane_content_cooker)
    nane_apply_cxx_warning_flags(nane_engine_gameplay_api_tests)
    add_test(NAME nane_engine_gameplay_api_tests COMMAND nane_engine_gameplay_api_tests)
endif()

if(TARGET nane::render)
    add_executable(nane_renderer_skinning_tests tests/renderer_skinning_tests.cpp)
    nane_configure_host(nane_renderer_skinning_tests)
    target_link_libraries(nane_renderer_skinning_tests PRIVATE nane::render nane_window_icon)
    add_dependencies(nane_renderer_skinning_tests nane_runtime_assets)
    add_test(NAME nane_renderer_skinning_tests COMMAND nane_renderer_skinning_tests)
    add_executable(nane_groom_benchmark EXCLUDE_FROM_ALL tests/groom_benchmark.cpp)
    nane_configure_host(nane_groom_benchmark)
    target_link_libraries(nane_groom_benchmark PRIVATE nane::render nane_window_icon)
    add_dependencies(nane_groom_benchmark nane_runtime_assets)
endif()

if(TARGET nane)
    add_executable(nane_game_ui_localization_tests
        tests/game_ui_localization_tests.cpp
    )
    target_compile_definitions(nane_game_ui_localization_tests PRIVATE
        NANE_VALIDATION_DEFAULT=0
    )
    target_link_libraries(
        nane_game_ui_localization_tests PRIVATE
        nane_engine
        nane_window_icon
        SDL3::SDL3
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
    )
    set_target_properties(nane_game_ui_localization_tests PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )
    if(WIN32)
        target_link_libraries(nane_game_ui_localization_tests PRIVATE shell32)
    endif()
    add_dependencies(nane_game_ui_localization_tests nane nane_runtime_assets)
    nane_apply_cxx_warning_flags(nane_game_ui_localization_tests)
    add_test(NAME nane_game_ui_localization_tests COMMAND nane_game_ui_localization_tests)
endif()

if(WIN32 AND NANE_HAS_gameplay)
    foreach(t IN ITEMS nane_core_tests nane_lighting_tests nane_groom_benchmark)
        if(TARGET ${t})
            target_compile_definitions(${t} PRIVATE NANE_TEST_HOST)
        endif()
    endforeach()
    add_library(nane_provider_fixture SHARED tests/provider_fixture.cpp)
    add_library(nane_provider_consumer SHARED tests/provider_consumer.cpp)
    add_executable(nane_provider_tests tests/provider_tests.cpp)
    foreach(t IN ITEMS nane_provider_fixture nane_provider_consumer nane_provider_tests)
        target_include_directories(${t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
        set_target_properties(${t} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
        nane_apply_cxx_warning_flags(${t})
    endforeach()
    target_link_libraries(nane_provider_tests PRIVATE nane_engine glm::glm nlohmann_json::nlohmann_json)
    add_dependencies(nane_provider_tests nane_provider_fixture nane_provider_consumer)
    add_test(NAME nane_provider_tests COMMAND nane_provider_tests
        $<TARGET_FILE:nane_provider_fixture> $<TARGET_FILE:nane_provider_consumer>)
    add_test(NAME nane_standard_plugins COMMAND nane_provider_tests --standard ${NANE_STANDARD_IDS})
    if(TARGET nane_plugin_jolt AND TARGET nane_plugin_weather)
        add_test(NAME nane_provider_replacement COMMAND nane_provider_tests
            $<TARGET_FILE:nane_provider_fixture> $<TARGET_FILE:nane_provider_consumer>
            $<TARGET_FILE:nane_plugin_jolt> $<TARGET_FILE:nane_plugin_weather>)
    endif()
    if(TARGET nane_core_tests AND TARGET nane_plugin_scatter)
        add_test(NAME nane_standard_scatter COMMAND nane_core_tests --plugins "${CMAKE_BINARY_DIR}/bin/plugins")
    endif()
    if(TARGET nane_lighting_tests AND TARGET nane_plugin_storm AND TARGET nane_plugin_rain AND TARGET nane_plugin_snow)
        add_test(NAME nane_standard_weather COMMAND nane_lighting_tests --plugins "${CMAKE_BINARY_DIR}/bin/plugins")
    endif()
endif()

if(TARGET nane_board)
    add_executable(nane_team_tests plugins/team/tests.cpp plugins/team/store.cpp plugins/team/images.cpp)
    nane_configure_host(nane_team_tests)
    target_compile_definitions(nane_team_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(nane_team_tests PRIVATE nane_engine nane_imgui bcrypt)
    add_test(NAME nane_team_tests COMMAND nane_team_tests)
endif()
