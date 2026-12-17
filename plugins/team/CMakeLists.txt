target_sources(nane_plugin_team PRIVATE store.cpp images.cpp panel.cpp "${dearimgui_SOURCE_DIR}/misc/cpp/imgui_stdlib.cpp")
target_link_libraries(nane_plugin_team PRIVATE nane_imgui nlohmann_json::nlohmann_json bcrypt)
target_compile_definitions(nane_plugin_team PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
