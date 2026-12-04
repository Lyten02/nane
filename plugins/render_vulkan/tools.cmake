# Explicit GPU numerical gate; ordinary CPU CTest does not silently require a GPU.
add_executable(nane_tone_mapping_gpu_tests EXCLUDE_FROM_ALL
    "${NANE_ENGINE_SOURCE}/tests/tone_mapping_gpu_tests.cpp" vulkan_context.cpp vma.cpp gpu_buffer.cpp)
nane_configure_executable(nane_tone_mapping_gpu_tests 0)
target_compile_definitions(nane_tone_mapping_gpu_tests PRIVATE
    "NANE_TONE_MAPPING_TEST_SPV=\"${NANE_ENGINE_SOURCE}/shaders/spv/tone_mapping_reference.comp.spv\"")
# Explicit exposure histogram/adaptation numeric gate; ordinary CTest stays CPU-only.
add_executable(nane_exposure_gpu_tests EXCLUDE_FROM_ALL
    "${NANE_ENGINE_SOURCE}/tests/exposure_gpu_tests.cpp" vulkan_context.cpp vma.cpp gpu_buffer.cpp)
nane_configure_executable(nane_exposure_gpu_tests 0)
target_compile_definitions(nane_exposure_gpu_tests PRIVATE
    "NANE_EXPOSURE_TEST_SPV=\"${NANE_ENGINE_SOURCE}/shaders/spv/exposure_reference.comp.spv\"")
# Explicit material numeric/ABI gate; never part of the ordinary CPU CTest run.
add_executable(nane_material_gpu_tests EXCLUDE_FROM_ALL
    "${NANE_ENGINE_SOURCE}/tests/material_gpu_tests.cpp" vulkan_context.cpp vma.cpp gpu_buffer.cpp)
nane_configure_executable(nane_material_gpu_tests 0)
target_compile_definitions(nane_material_gpu_tests PRIVATE
    "NANE_MATERIAL_TEST_SPV=\"${NANE_ENGINE_SOURCE}/shaders/spv/material_reference.comp.spv\"")
add_executable(nane_lod_fade_gpu_tests EXCLUDE_FROM_ALL
    "${NANE_ENGINE_SOURCE}/tests/lod_fade_gpu_tests.cpp" vulkan_context.cpp vma.cpp gpu_buffer.cpp)
nane_configure_executable(nane_lod_fade_gpu_tests 0)
target_compile_definitions(nane_lod_fade_gpu_tests PRIVATE
    "NANE_LOD_FADE_TEST_SPV=\"${NANE_ENGINE_SOURCE}/shaders/spv/lod_fade_reference.comp.spv\"")
# Explicit 3D LUT interpolation gate; ordinary CPU CTest never requires a GPU.
add_executable(nane_color_grading_gpu_tests EXCLUDE_FROM_ALL
    "${NANE_ENGINE_SOURCE}/tests/color_grading_gpu_tests.cpp" vulkan_context.cpp vma.cpp
    gpu_buffer.cpp gpu_texture.cpp)
nane_configure_executable(nane_color_grading_gpu_tests 0)
target_compile_definitions(nane_color_grading_gpu_tests PRIVATE
    "NANE_COLOR_GRADING_TEST_SPV=\"${NANE_ENGINE_SOURCE}/shaders/spv/color_grading_reference.comp.spv\"")
