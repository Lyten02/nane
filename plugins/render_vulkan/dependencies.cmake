# Developer-provided checkouts can change in place. Include their runtime build
# inputs in the DLL key; ordinary pinned packages already have an archive digest.
function(nane_hash_override output directory)
    if(NOT directory)
        return()
    endif()
    set(patterns "")
    foreach(pattern IN LISTS ARGN)
        list(APPEND patterns "${directory}/${pattern}")
    endforeach()
    file(GLOB_RECURSE inputs LIST_DIRECTORIES FALSE CONFIGURE_DEPENDS ${patterns})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs})
    set(hashes "")
    foreach(input IN LISTS inputs)
        file(SHA256 "${input}" digest)
        file(RELATIVE_PATH path "${directory}" "${input}")
        string(APPEND hashes "${path}:${digest}\n")
    endforeach()
    string(SHA256 digest "${hashes}")
    set(${output} "${digest}" PARENT_SCOPE)
endfunction()

nane_hash_override(headers_override "${FETCHCONTENT_SOURCE_DIR_VULKANHEADERS}" "include/*")
nane_hash_override(fsr_override "${FETCHCONTENT_SOURCE_DIR_FIDELITYFXSDK}"
    "ffx-api/CMakeLists.txt" "ffx-api/include/*" "ffx-api/src/*" "sdk/CMakeLists.txt"
    "sdk/include/*" "sdk/src/*" "sdk/libs/*" "sdk/tools/binary_store/*")
nane_dependency(vulkanheaders FILES include LICENSE.md)
nane_dependency(vulkanmemoryallocator FILES include LICENSE.txt)
nane_dependency(volk FILES volk.c volk.h LICENSE.md)

set(NANE_HAS_FSR3 OFF)
if(WIN32 AND MSVC)
    nane_dependency(fidelityfxsdk FILES ffx-api sdk LICENSE.txt EXCLUDE sdk/tools/ffx_shader_compiler)
    find_program(NANE_MSVC_LIB_EXECUTABLE NAMES lib.exe REQUIRED)
    set(runtime_script "${NANE_ENGINE_SOURCE}/cmake/build_fidelityfx.cmake")
    set(patch_script "${NANE_ENGINE_SOURCE}/cmake/patch_fidelityfx_fsr3.cmake")
    set(loader_exports "${NANE_ENGINE_SOURCE}/cmake/vulkan-1.def")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${runtime_script}" "${patch_script}" "${loader_exports}")
    file(SHA256 "${runtime_script}" recipe)
    file(SHA256 "${patch_script}" patch)
    file(SHA256 "${loader_exports}" exports)
    # The parent CMake cache may spell cl.exe using an 8.3 path. The external
    # VS build uses the selected VC tools independently of the parent flags.
    get_filename_component(vc_bin "${NANE_MSVC_LIB_EXECUTABLE}" DIRECTORY)
    string(SHA256 key "${nane_pin_fidelityfxsdk};${fidelityfxsdk_SOURCE_DIR};${vulkanheaders_SOURCE_DIR};${recipe};${patch};${exports}${headers_override}${fsr_override};${vc_bin}/cl.exe;${CMAKE_CXX_COMPILER_VERSION};$ENV{WindowsSDKVersion};$ENV{VCToolsVersion}")
    string(SUBSTRING "${key}" 0 16 key)
    set(NANE_FFX_RUNTIME_DLL "${CMAKE_BINARY_DIR}/bin/amd_fidelityfx_vk.dll")
    add_custom_command(OUTPUT "${NANE_FFX_RUNTIME_DLL}"
        COMMAND "${CMAKE_COMMAND}"
            "-DCACHE_ENTRY=${NANE_DEPENDENCY_CACHE}/fsr3-${key}"
            "-DWORK=${CMAKE_CURRENT_BINARY_DIR}/ffx-work"
            "-DSOURCE=${fidelityfxsdk_SOURCE_DIR}"
            "-DHEADERS=${vulkanheaders_SOURCE_DIR}/include"
            "-DTOOLSET=$ENV{VCToolsVersion}"
            "-DSDK_VERSION=$ENV{WindowsSDKVersion}"
            "-DLIB_TOOL=${NANE_MSVC_LIB_EXECUTABLE}"
            "-DOUTPUT=${NANE_FFX_RUNTIME_DLL}" -P "${runtime_script}"
        DEPENDS "${runtime_script}" "${patch_script}" "${loader_exports}"
        VERBATIM USES_TERMINAL)
    add_custom_target(nane_fidelityfx_runtime DEPENDS "${NANE_FFX_RUNTIME_DLL}")
    set(NANE_HAS_FSR3 ON)
endif()

add_library(nane_volk STATIC "${volk_SOURCE_DIR}/volk.c")
target_include_directories(nane_volk PUBLIC "${volk_SOURCE_DIR}" "${vulkanheaders_SOURCE_DIR}/include")
target_link_libraries(nane_volk PUBLIC ${CMAKE_DL_LIBS})
add_library(volk::volk ALIAS nane_volk)
