function(nane_configure_executable target editor_enabled)
    target_include_directories(${target} PRIVATE
        "${NANE_ENGINE_SOURCE}/src"
        "${NANE_ENGINE_SOURCE}/plugins/render_vulkan"
        "${vulkanmemoryallocator_SOURCE_DIR}/include"
        "${vulkanheaders_SOURCE_DIR}/include"
    )
    if(NANE_HAS_FSR3)
        target_include_directories(${target} PRIVATE
            "${fidelityfxsdk_SOURCE_DIR}/ffx-api/include"
        )
    endif()

    target_link_libraries(${target} PRIVATE
        nane_engine
        SDL3::SDL3
        volk::volk
        glm::glm
        nlohmann_json::nlohmann_json
        Threads::Threads
        meshoptimizer
    )
    if(WIN32)
        target_link_libraries(${target} PRIVATE shell32)
    endif()
    target_compile_definitions(${target} PRIVATE
        VK_NO_PROTOTYPES
        VMA_STATIC_VULKAN_FUNCTIONS=0
        VMA_DYNAMIC_VULKAN_FUNCTIONS=1
        GLM_FORCE_DEPTH_ZERO_TO_ONE
        GLM_FORCE_RADIANS
        "NANE_EDITOR_ENABLED=${editor_enabled}"
        "NANE_BUILD_TYPE=\"$<CONFIG>\""
        "NANE_VALIDATION_DEFAULT=$<IF:$<OR:$<BOOL:${NANE_ENABLE_VALIDATION}>,$<CONFIG:Debug>>,1,0>"
        "NANE_HAS_FSR3=$<IF:$<BOOL:${NANE_HAS_FSR3}>,1,0>"
    )

    if(MSVC)
        target_compile_options(
            ${target} PRIVATE
            /W4 /permissive- /Zc:preprocessor /GR- /EHsc
        )
        # Dense-scene editor initialization plus Vulkan loader/validation calls
        # can exhaust the default 1 MiB main-thread stack. Reserve virtual space;
        # Windows commits stack pages only as they are touched.
        target_link_options(${target} PRIVATE /STACK:8388608)
        if(NANE_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wshadow -fno-rtti
            $<$<CONFIG:Release>:-O3>
        )
        if(NANE_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()

    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    )

    if(NANE_HAS_FSR3)
        add_dependencies(${target} nane_fidelityfx_runtime)
    endif()
endfunction()
