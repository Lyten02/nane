# Called by the renderer after defining its staging target in the same directory.
# FILES are relative to bin and packaged under engine/. LIBRARIES travel beside the executable.
function(nane_render_manifest provider)
    cmake_parse_arguments(PAYLOAD "" "" "FILES;LIBRARIES" ${ARGN})
    if(TARGET SDL3-shared)
        add_dependencies(nane_runtime_assets SDL3-shared)
        if(WIN32)
            list(APPEND PAYLOAD_LIBRARIES "$<TARGET_FILE_NAME:SDL3-shared>")
        else()
            # Executables need the SONAME (libSDL3.so.0), not the versioned real file.
            list(APPEND PAYLOAD_LIBRARIES "$<TARGET_SONAME_FILE_NAME:SDL3-shared>")
        endif()
        list(REMOVE_DUPLICATES PAYLOAD_LIBRARIES)
    endif()
    set(json "{}")
    string(JSON json SET "${json}" version 1)
    string(JSON json SET "${json}" provider "\"${provider}\"")
    foreach(group IN ITEMS FILES LIBRARIES)
        string(TOLOWER "${group}" key)
        set(items "[]")
        set(i 0)
        foreach(path IN LISTS PAYLOAD_${group})
            string(JSON items SET "${items}" ${i} "\"${path}\"")
            math(EXPR i "${i} + 1")
        endforeach()
        string(JSON json SET "${json}" "${key}" "${items}")
    endforeach()
    set(manifest "${CMAKE_CURRENT_BINARY_DIR}/render_runtime.json")
    file(GENERATE OUTPUT "${manifest}" CONTENT "${json}\n")
    add_custom_command(TARGET nane_runtime_assets POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/bin"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${manifest}" "${CMAKE_BINARY_DIR}/bin/render_runtime.json"
        VERBATIM)
endfunction()
