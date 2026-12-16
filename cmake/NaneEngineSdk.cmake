include_guard(GLOBAL)

cmake_minimum_required(VERSION 3.22)

# Launcher sets NANE_ENGINE_BIN for a prebuilt SDK. A fresh IDE configure
# can also resolve the exact Release selected by Build Game. Do not cache
# the derived paths, so changing the binding takes effect on reconfigure.
if(WIN32 AND CMAKE_BUILD_TYPE STREQUAL "Release")
    set(_nane_binding "${CMAKE_SOURCE_DIR}/.nane/engine-bin.txt")
    if(DEFINED ENV{NANE_ENGINE_BIN} AND EXISTS "$ENV{NANE_ENGINE_BIN}/nane-release.json")
        file(TO_CMAKE_PATH "$ENV{NANE_ENGINE_BIN}" _nane_bound_bin)
    elseif(NOT NANE_ENGINE_ROOT AND NOT NANE_ENGINE_SDK_BUILD_DIR AND
           NOT DEFINED ENV{NANE_ENGINE_ROOT} AND EXISTS "${_nane_binding}")
        file(STRINGS "${_nane_binding}" _nane_bound_bin LIMIT_COUNT 1 ENCODING UTF-8)
        file(TO_CMAKE_PATH "${_nane_bound_bin}" _nane_bound_bin)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_nane_binding}")
    endif()
    if(_nane_bound_bin)
        get_filename_component(_nane_tree "${_nane_bound_bin}" DIRECTORY)
        if(EXISTS "${_nane_bound_bin}/nane-release.json")
            set(NANE_ENGINE_ROOT "${_nane_tree}")
        else()
            get_filename_component(NANE_ENGINE_ROOT "${_nane_tree}/../.." ABSOLUTE)
        endif()
        set(NANE_ENGINE_SDK_BUILD_DIR "${_nane_tree}")
    endif()
endif()

if(NOT DEFINED NANE_ENGINE_ROOT OR "${NANE_ENGINE_ROOT}" STREQUAL "")
    if(DEFINED ENV{NANE_ENGINE_ROOT} AND NOT "$ENV{NANE_ENGINE_ROOT}" STREQUAL "")
        set(_nane_candidate_root "$ENV{NANE_ENGINE_ROOT}")
    elseif(EXISTS "${CMAKE_CURRENT_LIST_DIR}/../bin/nane-release.json")
        get_filename_component(_nane_candidate_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/../../nane/src/game_module_api.hpp")
        get_filename_component(_nane_candidate_root "${CMAKE_SOURCE_DIR}/../../nane" ABSOLUTE)
    elseif(EXISTS "${CMAKE_SOURCE_DIR}/../../CMakeLists.txt" AND
           EXISTS "${CMAKE_SOURCE_DIR}/../../src/game_module_api.hpp")
        get_filename_component(_nane_candidate_root "${CMAKE_SOURCE_DIR}/../.." ABSOLUTE)
    else()
        get_filename_component(_nane_candidate_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
        if(EXISTS "${_nane_candidate_root}/../src/game_module_api.hpp")
            get_filename_component(_nane_candidate_root "${_nane_candidate_root}/.." ABSOLUTE)
        endif()
    endif()
    set(NANE_ENGINE_ROOT "${_nane_candidate_root}" CACHE PATH "Root directory of the nane repository")
endif()

set(NANE_ENGINE_SDK_BUILD_DIR "" CACHE PATH "Optional explicit engine build directory (e.g. build/windows-asan)")

string(TOUPPER "${CMAKE_BUILD_TYPE}" _nane_build_type_upper)
if(DEFINED CMAKE_CONFIGURATION_TYPES AND NOT "${CMAKE_CONFIGURATION_TYPES}" STREQUAL "")
    set(_nane_is_multi_config TRUE)
else()
    set(_nane_is_multi_config FALSE)
endif()
if("${_nane_build_type_upper}" STREQUAL "DEBUG")
    set(_nane_is_debug TRUE)
else()
    set(_nane_is_debug FALSE)
endif()
set(_nane_is_asan FALSE)
if(CMAKE_CXX_FLAGS MATCHES "[/-]fsanitize=address")
    set(_nane_is_asan TRUE)
elseif(NOT "${_nane_build_type_upper}" STREQUAL "" AND
       CMAKE_CXX_FLAGS_${_nane_build_type_upper} MATCHES "[/-]fsanitize=address")
    set(_nane_is_asan TRUE)
endif()
if(_nane_is_debug)
    set(_nane_expected_stem "nane_engined")
else()
    set(_nane_expected_stem "nane_engine")
endif()
# Windows links nane_engine.dll through its import library. ELF platforms link
# libnane_engine.so directly, so the "import library" is the shared object itself.
if(WIN32)
    set(_nane_tree_prefix "windows")
    set(_nane_engine_prefix "")
    set(_nane_engine_suffix ".dll")
    set(_nane_implib_suffix ".lib")
else()
    set(_nane_tree_prefix "linux")
    set(_nane_engine_prefix "lib")
    set(_nane_engine_suffix ".so")
    set(_nane_implib_suffix ".so")
endif()
set(_nane_expected_file "${_nane_engine_prefix}${_nane_expected_stem}${_nane_engine_suffix}")

function(_nane_locate_sdk_pair out_dll out_lib base_dir)
    foreach(_nane_stem IN LISTS ARGN)
        set(_nane_dll_candidate "${base_dir}/bin/${_nane_engine_prefix}${_nane_stem}${_nane_engine_suffix}")
        if(WIN32)
            set(_nane_lib_candidate "${base_dir}/lib/${_nane_stem}${_nane_implib_suffix}")
            if(NOT EXISTS "${_nane_lib_candidate}")
                set(_nane_lib_candidate "${base_dir}/bin/${_nane_stem}${_nane_implib_suffix}")
            endif()
        else()
            set(_nane_lib_candidate "${_nane_dll_candidate}")
        endif()
        if(EXISTS "${_nane_dll_candidate}" AND EXISTS "${_nane_lib_candidate}")
            set(${out_dll} "${_nane_dll_candidate}" PARENT_SCOPE)
            set(${out_lib} "${_nane_lib_candidate}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
endfunction()

function(_nane_locate_project_sdk_pair out_dll out_lib proj_dir)
    foreach(_nane_stem IN LISTS ARGN)
        set(_nane_dll_candidate "${proj_dir}/${_nane_engine_prefix}${_nane_stem}${_nane_engine_suffix}")
        if(WIN32)
            set(_nane_lib_candidate "${proj_dir}/engine/lib/${_nane_stem}${_nane_implib_suffix}")
        else()
            set(_nane_lib_candidate "${_nane_dll_candidate}")
        endif()
        if(EXISTS "${_nane_dll_candidate}" AND EXISTS "${_nane_lib_candidate}")
            set(${out_dll} "${_nane_dll_candidate}" PARENT_SCOPE)
            set(${out_lib} "${_nane_lib_candidate}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
endfunction()

unset(NANE_ENGINE_DLL)
unset(NANE_ENGINE_IMP_LIB)
set(_nane_release_dll "")
set(_nane_release_lib "")
set(_nane_debug_dll "")
set(_nane_debug_lib "")

if(NOT "${NANE_ENGINE_SDK_BUILD_DIR}" STREQUAL "")
    if(_nane_is_multi_config)
        _nane_locate_sdk_pair(_nane_release_dll _nane_release_lib "${NANE_ENGINE_SDK_BUILD_DIR}" nane_engine)
        _nane_locate_sdk_pair(_nane_debug_dll _nane_debug_lib "${NANE_ENGINE_SDK_BUILD_DIR}" nane_engined)
        if(NOT "${_nane_release_dll}" STREQUAL "" AND NOT "${_nane_release_lib}" STREQUAL "")
            set(NANE_ENGINE_DLL "${_nane_release_dll}")
            set(NANE_ENGINE_IMP_LIB "${_nane_release_lib}")
        else()
            set(NANE_ENGINE_DLL "${_nane_debug_dll}")
            set(NANE_ENGINE_IMP_LIB "${_nane_debug_lib}")
        endif()
    elseif(_nane_is_debug)
        _nane_locate_sdk_pair(NANE_ENGINE_DLL NANE_ENGINE_IMP_LIB "${NANE_ENGINE_SDK_BUILD_DIR}" nane_engined)
    else()
        _nane_locate_sdk_pair(NANE_ENGINE_DLL NANE_ENGINE_IMP_LIB "${NANE_ENGINE_SDK_BUILD_DIR}" nane_engine)
    endif()
else()
    _nane_locate_project_sdk_pair(_nane_release_dll _nane_release_lib "${CMAKE_SOURCE_DIR}" nane_engine)
    if("${_nane_release_dll}" STREQUAL "" OR "${_nane_release_lib}" STREQUAL "")
        if(EXISTS "${NANE_ENGINE_ROOT}/bin/nane-release.json")
            _nane_locate_sdk_pair(_nane_release_dll _nane_release_lib "${NANE_ENGINE_ROOT}" nane_engine)
        endif()
    endif()
    if("${_nane_release_dll}" STREQUAL "" OR "${_nane_release_lib}" STREQUAL "")
        foreach(_nane_cfg IN ITEMS ${_nane_tree_prefix}-release ${_nane_tree_prefix}-asan)
            _nane_locate_sdk_pair(_nane_release_dll _nane_release_lib "${NANE_ENGINE_ROOT}/build/${_nane_cfg}" nane_engine)
            if(NOT "${_nane_release_dll}" STREQUAL "" AND NOT "${_nane_release_lib}" STREQUAL "")
                break()
            endif()
        endforeach()
    endif()

    _nane_locate_project_sdk_pair(_nane_debug_dll _nane_debug_lib "${CMAKE_SOURCE_DIR}" nane_engined)
    if("${_nane_debug_dll}" STREQUAL "" OR "${_nane_debug_lib}" STREQUAL "")
        _nane_locate_sdk_pair(_nane_debug_dll _nane_debug_lib "${NANE_ENGINE_ROOT}/build/${_nane_tree_prefix}-debug" nane_engined)
    endif()

    if(_nane_is_multi_config)
        if(NOT "${_nane_release_dll}" STREQUAL "" AND NOT "${_nane_release_lib}" STREQUAL "")
            set(NANE_ENGINE_DLL "${_nane_release_dll}")
            set(NANE_ENGINE_IMP_LIB "${_nane_release_lib}")
        else()
            set(NANE_ENGINE_DLL "${_nane_debug_dll}")
            set(NANE_ENGINE_IMP_LIB "${_nane_debug_lib}")
        endif()
    elseif(_nane_is_debug)
        set(NANE_ENGINE_DLL "${_nane_debug_dll}")
        set(NANE_ENGINE_IMP_LIB "${_nane_debug_lib}")
    elseif(_nane_is_asan)
        _nane_locate_sdk_pair(NANE_ENGINE_DLL NANE_ENGINE_IMP_LIB "${NANE_ENGINE_ROOT}/build/${_nane_tree_prefix}-asan" nane_engine)
        if("${NANE_ENGINE_DLL}" STREQUAL "" OR "${NANE_ENGINE_IMP_LIB}" STREQUAL "")
            set(NANE_ENGINE_DLL "${_nane_release_dll}")
            set(NANE_ENGINE_IMP_LIB "${_nane_release_lib}")
        endif()
    else()
        set(NANE_ENGINE_DLL "${_nane_release_dll}")
        set(NANE_ENGINE_IMP_LIB "${_nane_release_lib}")
    endif()
endif()

if(NOT DEFINED NANE_ENGINE_DLL OR "${NANE_ENGINE_DLL}" STREQUAL "" OR NOT EXISTS "${NANE_ENGINE_DLL}")
    message(FATAL_ERROR
        "Unable to locate ${_nane_expected_file} for build type '${CMAKE_BUILD_TYPE}'. Build the matching engine configuration first or set NANE_ENGINE_SDK_BUILD_DIR.")
endif()
if(NOT DEFINED NANE_ENGINE_IMP_LIB OR "${NANE_ENGINE_IMP_LIB}" STREQUAL "" OR NOT EXISTS "${NANE_ENGINE_IMP_LIB}")
    message(FATAL_ERROR
        "Unable to locate the ${_nane_expected_stem}${_nane_implib_suffix} link library for build type '${CMAKE_BUILD_TYPE}'. Build the matching engine configuration first or set NANE_ENGINE_SDK_BUILD_DIR.")
endif()

get_filename_component(NANE_ENGINE_DLL_NAME "${NANE_ENGINE_DLL}" NAME)

set(_nane_engine_include_dirs "")
if(EXISTS "${CMAKE_SOURCE_DIR}/engine/include")
    list(APPEND _nane_engine_include_dirs "${CMAKE_SOURCE_DIR}/engine/include")
endif()
if(EXISTS "${NANE_ENGINE_ROOT}/src")
    # Match engine class layouts to the DLL selected above.
    if(NANE_ENGINE_DLL STREQUAL "${CMAKE_SOURCE_DIR}/${NANE_ENGINE_DLL_NAME}")
        list(APPEND _nane_engine_include_dirs "${NANE_ENGINE_ROOT}/src")
    else()
        list(PREPEND _nane_engine_include_dirs "${NANE_ENGINE_ROOT}/src")
    endif()
endif()
get_filename_component(_nane_selected_bin "${NANE_ENGINE_DLL}" DIRECTORY)
if(EXISTS "${_nane_selected_bin}/nane-release.json" AND EXISTS "${_nane_selected_bin}/../include/game_module_api.hpp")
    list(PREPEND _nane_engine_include_dirs "${_nane_selected_bin}/../include")
endif()
if(_nane_engine_include_dirs STREQUAL "")
    message(FATAL_ERROR
        "Unable to locate nane headers in '${CMAKE_SOURCE_DIR}/engine/include' or '${NANE_ENGINE_ROOT}/src'.")
endif()

# New engine trees publish their exact header roots. Older SDK trees keep
# them under _deps. A standalone bundled SDK can also carry both include trees.
get_filename_component(_nane_selected_bin "${NANE_ENGINE_DLL}" DIRECTORY)
set(_nane_sdk_headers "")
if(EXISTS "${_nane_selected_bin}/nane-release.json" AND EXISTS "${_nane_selected_bin}/../include/glm/glm.hpp" AND
   EXISTS "${_nane_selected_bin}/../include/nlohmann/json.hpp")
    set(_nane_sdk_headers "${_nane_selected_bin}/../include")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/engine/include/glm/glm.hpp" AND
   EXISTS "${CMAKE_SOURCE_DIR}/engine/include/nlohmann/json.hpp" AND
   NANE_ENGINE_DLL STREQUAL "${CMAKE_SOURCE_DIR}/${NANE_ENGINE_DLL_NAME}")
    set(_nane_sdk_headers "${CMAKE_SOURCE_DIR}/engine/include")
endif()
foreach(_nane_tree IN ITEMS "${_nane_selected_bin}/.." "${NANE_ENGINE_SDK_BUILD_DIR}"
        "${NANE_ENGINE_ROOT}/build/${_nane_tree_prefix}-release" "${NANE_ENGINE_ROOT}/build/${_nane_tree_prefix}-debug"
        "${NANE_ENGINE_ROOT}/build/${_nane_tree_prefix}-asan")
    if(_nane_sdk_headers)
        break()
    endif()
    if(NOT _nane_tree)
        continue()
    endif()
    set(_nane_glm "${_nane_tree}/_deps/glm-src")
    set(_nane_json "${_nane_tree}/_deps/nlohmann_json-src/include")
    if(EXISTS "${_nane_tree}/nane_sdk_includes.txt")
        file(STRINGS "${_nane_tree}/nane_sdk_includes.txt" _nane_paths ENCODING UTF-8)
        list(LENGTH _nane_paths _nane_count)
        if(_nane_count EQUAL 2)
            list(GET _nane_paths 0 _nane_glm)
            list(GET _nane_paths 1 _nane_json)
        endif()
    endif()
    if(EXISTS "${_nane_glm}/glm/glm.hpp" AND EXISTS "${_nane_json}/nlohmann/json.hpp")
        set(_nane_sdk_headers "${_nane_glm}" "${_nane_json}")
    endif()
endforeach()
if(_nane_sdk_headers)
    list(APPEND _nane_engine_include_dirs ${_nane_sdk_headers})
elseif(NOT EXISTS "${CMAKE_SOURCE_DIR}/engine/include/glm/glm.hpp" OR
       NOT EXISTS "${CMAKE_SOURCE_DIR}/engine/include/nlohmann/json.hpp")
    # A standalone project also shares its source-only headers across its three
    # configurations. Each FetchContent sub-build and its stamps stay local.
    set(_nane_header_cache "${CMAKE_SOURCE_DIR}/engine/deps")
    set(_nane_glm_cache "${_nane_header_cache}/glm-0af55ccecd98")
    set(_nane_json_cache "${_nane_header_cache}/json-b8cb0ef2dd7f")
    file(MAKE_DIRECTORY "${_nane_header_cache}")
    file(LOCK "${_nane_header_cache}/headers.lock" GUARD FILE TIMEOUT 600)
    if(EXISTS "${_nane_glm_cache}/.complete" AND NOT FETCHCONTENT_SOURCE_DIR_GLM)
        set(FETCHCONTENT_SOURCE_DIR_GLM "${_nane_glm_cache}")
    endif()
    if(EXISTS "${_nane_json_cache}/.complete" AND NOT FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON)
        set(FETCHCONTENT_SOURCE_DIR_NLOHMANN_JSON "${_nane_json_cache}")
    endif()
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(glm
        URL https://codeload.github.com/g-truc/glm/tar.gz/0af55ccecd98d4e5a8d1fad7de25ba429d60e863
        URL_HASH SHA256=e7f187d83523f505eb38dd25d297ea6c0d4ed856d733e808f18253f5a8fa88a0
        SOURCE_DIR "${_nane_glm_cache}" SOURCE_SUBDIR header_only)
    FetchContent_Declare(nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.12.0/include.zip
        URL_HASH SHA256=b8cb0ef2dd7f57f18933997c9934bb1fa962594f701cd5a8d3c2c80541559372
        SOURCE_DIR "${_nane_json_cache}" SOURCE_SUBDIR header_only)
    FetchContent_MakeAvailable(glm nlohmann_json)
    if(glm_SOURCE_DIR STREQUAL _nane_glm_cache)
        file(TOUCH "${_nane_glm_cache}/.complete")
    endif()
    if(nlohmann_json_SOURCE_DIR STREQUAL _nane_json_cache)
        file(TOUCH "${_nane_json_cache}/.complete")
    endif()
    set(_nane_json "${nlohmann_json_SOURCE_DIR}")
    if(EXISTS "${_nane_json}/include/nlohmann/json.hpp")
        set(_nane_json "${_nane_json}/include")
    endif()
    list(APPEND _nane_engine_include_dirs "${glm_SOURCE_DIR}" "${_nane_json}")
endif()

if(MSVC AND _nane_is_asan)
    add_link_options(/INCREMENTAL:NO)
endif()

if(NOT TARGET nane::engine)
    add_library(nane::engine SHARED IMPORTED GLOBAL)
    set_target_properties(nane::engine PROPERTIES
        IMPORTED_LOCATION "${NANE_ENGINE_DLL}"
        IMPORTED_IMPLIB "${NANE_ENGINE_IMP_LIB}"
        INTERFACE_INCLUDE_DIRECTORIES "${_nane_engine_include_dirs}"
        INTERFACE_COMPILE_DEFINITIONS "GLM_FORCE_DEPTH_ZERO_TO_ONE;GLM_FORCE_RADIANS"
        INTERFACE_COMPILE_FEATURES cxx_std_23
    )
    if(_nane_is_multi_config)
        if(NOT "${_nane_debug_dll}" STREQUAL "" AND NOT "${_nane_debug_lib}" STREQUAL "")
            set_target_properties(nane::engine PROPERTIES
                IMPORTED_LOCATION_DEBUG "${_nane_debug_dll}"
                IMPORTED_IMPLIB_DEBUG "${_nane_debug_lib}"
            )
        endif()
        if(NOT "${_nane_release_dll}" STREQUAL "" AND NOT "${_nane_release_lib}" STREQUAL "")
            set_target_properties(nane::engine PROPERTIES
                IMPORTED_LOCATION_RELEASE "${_nane_release_dll}"
                IMPORTED_IMPLIB_RELEASE "${_nane_release_lib}"
                IMPORTED_LOCATION_RELWITHDEBINFO "${_nane_release_dll}"
                IMPORTED_IMPLIB_RELWITHDEBINFO "${_nane_release_lib}"
                IMPORTED_LOCATION_MINSIZEREL "${_nane_release_dll}"
                IMPORTED_IMPLIB_MINSIZEREL "${_nane_release_lib}"
            )
        endif()
    endif()
endif()

if(NOT _nane_is_debug AND NOT _nane_is_asan)
    set(_nane_default_stage_module ON)
else()
    set(_nane_default_stage_module OFF)
endif()
option(
    NANE_STAGE_MODULE_TO_PROJECT_BIN
    "Stage compiled game module DLL into <project>/bin after build"
    ${_nane_default_stage_module}
)

function(nane_add_game_module target_name)
    cmake_parse_arguments(NANE_MOD "" "OUTPUT_NAME" "SOURCES" ${ARGN})
    if(NOT NANE_MOD_SOURCES)
        message(FATAL_ERROR "nane_add_game_module(${target_name}) requires SOURCES")
    endif()
    set(_out_name "${NANE_MOD_OUTPUT_NAME}")
    if("${_out_name}" STREQUAL "")
        set(_out_name "${target_name}")
    endif()

    add_library(${target_name} SHARED ${NANE_MOD_SOURCES})
    target_link_libraries(${target_name} PUBLIC nane::engine)
    target_compile_features(${target_name} PUBLIC cxx_std_23)
    set_target_properties(${target_name} PROPERTIES
        WINDOWS_EXPORT_ALL_SYMBOLS ON
        OUTPUT_NAME "${_out_name}"
        DEBUG_POSTFIX ""
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
    )
    if(NOT WIN32)
        # The project manifest names bin/<name>.dll; the engine loads bin/<name>.so here.
        set_target_properties(${target_name} PROPERTIES
            PREFIX ""
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
        )
    endif()
    if(MSVC)
        target_compile_options(${target_name} PRIVATE
            /W4 /permissive- /Zc:preprocessor /GR- /EHsc
        )
    else()
        target_compile_options(${target_name} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wshadow -fno-rtti
        )
    endif()
    # Only Ship installs engine DLLs. Module builds stage the game code alone.
    if(NANE_STAGE_MODULE_TO_PROJECT_BIN)
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_SOURCE_DIR}/bin"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:${target_name}>"
                "${CMAKE_SOURCE_DIR}/bin/$<TARGET_FILE_NAME:${target_name}>"
            COMMENT "Staging $<TARGET_FILE_NAME:${target_name}> into project bin/"
        )
    endif()
endfunction()
