function(nane_apply_cxx_warning_flags target)
    if(MSVC)
        target_compile_options(${target} PRIVATE
            /W4 /permissive- /Zc:preprocessor /GR- /EHsc
        )
        if(NANE_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE
            -Wall -Wextra -Wpedantic -Wconversion -Wshadow -fno-rtti
        )
        if(NANE_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()

function(nane_configure_host target)
    nane_apply_cxx_warning_flags(${target})
    target_compile_features(${target} PRIVATE cxx_std_23)
    target_compile_definitions(${target} PRIVATE NANE_EDITOR_ENABLED=1
        "NANE_BUILD_TYPE=\"$<CONFIG>\""
        "NANE_VALIDATION_DEFAULT=$<IF:$<OR:$<BOOL:${NANE_ENABLE_VALIDATION}>,$<CONFIG:Debug>>,1,0>")
    if(MSVC)
        target_link_options(${target} PRIVATE /STACK:8388608)
        target_include_directories(${target} PRIVATE "$<$<COMPILE_LANGUAGE:RC>:${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../resources>")
        set(icon_dir "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../branding/icons")
        string(REPLACE "_" "-" icon_name "${target}")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/${icon_name}.ico")
            set(icon_dir "${CMAKE_CURRENT_SOURCE_DIR}/resources")
        endif()
        if(EXISTS "${icon_dir}/${icon_name}.ico" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/${target}.rc")
            set_source_files_properties("resources/${target}.rc" PROPERTIES
                INCLUDE_DIRECTORIES "${icon_dir}"
                OBJECT_DEPENDS "${icon_dir}/${icon_name}.ico")
        endif()
    endif()
    set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endfunction()
