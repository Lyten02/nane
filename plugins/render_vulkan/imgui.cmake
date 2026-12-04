# v1.92.8 stores the first secondary viewport's VkFormat address in the
# long-lived backend InitInfo. That viewport can then be destroyed while the
# pointer is retained. Generate a reviewable pinned-source patch that moves
# the format into backend-owned storage. We also keep the renderer contract's
# IMMEDIATE -> MAILBOX -> FIFO preference for secondary windows.
set(
    NANE_IMGUI_GENERATED_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/generated/imgui"
)
file(MAKE_DIRECTORY "${NANE_IMGUI_GENERATED_DIR}")
file(
    READ
    "${dearimgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp"
    NANE_IMGUI_VULKAN_SOURCE
)
set(
    NANE_IMGUI_PIPELINE_MEMBER_MARKER
    "    VkPipeline                  PipelineForViewports;   // pipeline for secondary viewports (created by backend)"
)
set(
    NANE_IMGUI_FORMAT_POINTER_MARKER
    "            pipeline_info->PipelineRenderingCreateInfo.pColorAttachmentFormats = &wd->SurfaceFormat.format;"
)
set(
    NANE_IMGUI_PRESENT_MODES_MARKER
    "    VkPresentModeKHR present_modes[] = { VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_FIFO_KHR };"
)
foreach(
    NANE_IMGUI_PATCH_MARKER IN ITEMS
    NANE_IMGUI_PIPELINE_MEMBER_MARKER
    NANE_IMGUI_FORMAT_POINTER_MARKER
    NANE_IMGUI_PRESENT_MODES_MARKER
)
    string(
        FIND
        "${NANE_IMGUI_VULKAN_SOURCE}"
        "${${NANE_IMGUI_PATCH_MARKER}}"
        NANE_IMGUI_PATCH_MARKER_POSITION
    )
    if(NANE_IMGUI_PATCH_MARKER_POSITION EQUAL -1)
        message(FATAL_ERROR
            "Pinned Dear ImGui Vulkan backend marker "
            "${NANE_IMGUI_PATCH_MARKER} was not found"
        )
    endif()
endforeach()
set(NANE_IMGUI_VULKAN_PATCHED "${NANE_IMGUI_VULKAN_SOURCE}")
string(
    REPLACE
    "${NANE_IMGUI_PIPELINE_MEMBER_MARKER}"
    "    VkPipeline                  PipelineForViewports;   // pipeline for secondary viewports (created by backend)\n    VkFormat                    PipelineForViewportsColorFormat; // nane: lifetime owned by backend"
    NANE_IMGUI_VULKAN_PATCHED
    "${NANE_IMGUI_VULKAN_PATCHED}"
)
string(
    REPLACE
    "${NANE_IMGUI_FORMAT_POINTER_MARKER}"
    "            bd->PipelineForViewportsColorFormat = wd->SurfaceFormat.format;\n            pipeline_info->PipelineRenderingCreateInfo.pColorAttachmentFormats = &bd->PipelineForViewportsColorFormat;"
    NANE_IMGUI_VULKAN_PATCHED
    "${NANE_IMGUI_VULKAN_PATCHED}"
)
string(
    REPLACE
    "${NANE_IMGUI_PRESENT_MODES_MARKER}"
    "    VkPresentModeKHR present_modes[] = { VK_PRESENT_MODE_IMMEDIATE_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_FIFO_KHR };"
    NANE_IMGUI_VULKAN_PATCHED
    "${NANE_IMGUI_VULKAN_PATCHED}"
)
if(NANE_IMGUI_VULKAN_PATCHED STREQUAL NANE_IMGUI_VULKAN_SOURCE)
    message(FATAL_ERROR
        "Pinned Dear ImGui Vulkan backend patch markers were not found"
    )
endif()
file(
    WRITE
    "${NANE_IMGUI_GENERATED_DIR}/imgui_impl_vulkan_nane.cpp"
    "${NANE_IMGUI_VULKAN_PATCHED}"
)

add_library(nane_imgui_vk STATIC imgui_vulkan_backend.cpp)
target_include_directories(nane_imgui_vk PRIVATE "${NANE_IMGUI_GENERATED_DIR}")
target_compile_definitions(nane_imgui_vk PRIVATE IMGUI_IMPL_VULKAN_USE_VOLK VK_NO_PROTOTYPES)
target_link_libraries(nane_imgui_vk PUBLIC nane_imgui volk::volk)

add_library(nane_render_gui STATIC gui_window.cpp render_gui.cpp ui_texture_preview.cpp)
nane_configure_executable(nane_render_gui 1)
target_link_libraries(nane_render_gui PUBLIC nane::render nane_imgui PRIVATE nane_imgui_vk)
add_library(nane::render_gui ALIAS nane_render_gui)
