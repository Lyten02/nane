target_sources(nane_engine PRIVATE audio_engine.cpp)
target_include_directories(nane_engine PRIVATE "${NANE_ENGINE_SOURCE}/modules/audio_content")

foreach(effect IN ITEMS thunder rain)
    set(bank "${NANE_ENGINE_SOURCE}/resources/audio/${effect}.flac")
    set(source "${CMAKE_CURRENT_BINARY_DIR}/generated/${effect}_recordings.cpp")
    add_custom_command(OUTPUT "${source}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT=${bank}" "-DOUTPUT=${source}" "-DEFFECT=${effect}"
                -P "${NANE_ENGINE_SOURCE}/cmake/embed_weather_audio.cmake"
        DEPENDS "${bank}" "${NANE_ENGINE_SOURCE}/cmake/embed_weather_audio.cmake"
        VERBATIM)
    list(APPEND banks "${source}")
endforeach()

add_custom_target(nane_weather_banks DEPENDS "${banks}")
add_dependencies(nane_engine nane_weather_banks)
target_sources(nane_engine PRIVATE ${banks})
