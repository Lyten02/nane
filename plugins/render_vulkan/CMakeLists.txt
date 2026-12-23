include(dependencies.cmake)
include(configure.cmake)

add_library(nane_render_vulkan STATIC
    render_backend.cpp renderer.cpp renderer_scene.cpp renderer_lighting.cpp spot_shadow.cpp
    renderer_gpu_visibility.cpp renderer_static_batches.cpp renderer_cluster_lod.cpp renderer_wireframe.cpp renderer_assets.cpp
    graphics_pipeline.cpp pipeline_cache.cpp fsr3_upscaler.cpp
    gpu_buffer.cpp
    gpu_texture.cpp
    swapchain.cpp
    upload_batch.cpp
    vma.cpp
    vulkan_context.cpp
)
nane_configure_executable(nane_render_vulkan 1)
target_link_libraries(nane_render_vulkan PUBLIC nane_engine SDL3::SDL3)
add_library(nane::render ALIAS nane_render_vulkan)

if(TARGET nane_imgui)
    include(imgui.cmake)
endif()

include(assets.cmake)

include(tools.cmake)
