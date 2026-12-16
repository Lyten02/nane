# Install each configuration to a separate prefix to preserve the MSVC ABI.
nane_install_standard_plugins(runtime NaneTools)
foreach(lib IN ITEMS nane_studio nane_render_gui nane_render_vulkan meshoptimizer nane_imgui_vk nane_volk nane_imgui nane_window_icon)
    install(FILES "$<TARGET_FILE:${lib}>" DESTINATION lib COMPONENT NaneTools)
endforeach()
foreach(lib IN ITEMS nane_engine SDL3-shared)
    install(FILES "$<TARGET_LINKER_FILE:${lib}>" DESTINATION lib COMPONENT NaneTools)
    install(FILES "$<TARGET_FILE:${lib}>" DESTINATION runtime COMPONENT NaneTools)
endforeach()
install(FILES "${CMAKE_BINARY_DIR}/bin/amd_fidelityfx_vk.dll" DESTINATION runtime COMPONENT NaneTools OPTIONAL)
install(FILES "${CMAKE_BINARY_DIR}/tools/render_runtime.json"
    DESTINATION runtime COMPONENT NaneTools)
install(DIRECTORY "${CMAKE_BINARY_DIR}/bin/assets" "${CMAKE_BINARY_DIR}/bin/shaders" "${CMAKE_BINARY_DIR}/bin/LICENSES"
    DESTINATION runtime COMPONENT NaneTools)
install(DIRECTORY src/ DESTINATION include COMPONENT NaneTools FILES_MATCHING PATTERN "*.hpp" PATTERN "*.h" PATTERN "*.inl")
install(DIRECTORY "${glm_SOURCE_DIR}/glm" "${nlohmann_json_SOURCE_DIR}/include/nlohmann" "${sdl3_SOURCE_DIR}/include/SDL3"
    DESTINATION include COMPONENT NaneTools)
install(FILES "${meshoptimizer_SOURCE_DIR}/src/meshoptimizer.h" "${stb_image_SOURCE_DIR}/stb_image.h"
    "${imguizmo_SOURCE_DIR}/src/ImGuizmo.h" "${dearimgui_SOURCE_DIR}/backends/imgui_impl_sdl3.h"
    DESTINATION include COMPONENT NaneTools)
# Include the source package so offline studio builds need no additional checkout.
install(FILES "${NaneUiKit_DIR}/NaneUiKitConfig.cmake" "${NaneUiKit_DIR}/NaneUiKitConfigVersion.cmake"
    DESTINATION ui-kit COMPONENT NaneTools)
install(FILES "${NaneUiKit_DIR}/src/ui_kit.cpp" DESTINATION ui-kit/src COMPONENT NaneTools)
install(FILES "${NaneUiKit_DIR}/include/nane/ui_kit.hpp" DESTINATION ui-kit/include/nane COMPONENT NaneTools)
install(FILES "${NaneUiKit_DIR}/include/nane/ui_kit.hpp" DESTINATION include/nane COMPONENT NaneTools)
file(GLOB imgui_headers "${dearimgui_SOURCE_DIR}/*.h")
install(FILES ${imgui_headers} DESTINATION include COMPONENT NaneTools)
configure_file(cmake/NaneToolsConfig.cmake.in "${CMAKE_BINARY_DIR}/NaneToolsConfig.cmake" @ONLY)
install(FILES "${CMAKE_BINARY_DIR}/NaneToolsConfig.cmake" cmake/NaneHost.cmake DESTINATION cmake COMPONENT NaneTools)
if(CMAKE_GENERATOR STREQUAL "Ninja")
    file(TO_CMAKE_PATH "${CMAKE_MAKE_PROGRAM}" ninja_path)
    install(PROGRAMS "${ninja_path}" DESTINATION tools COMPONENT NaneTools)
endif()
