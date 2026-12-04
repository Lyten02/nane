if(NOT TARGET nane::render OR NOT NANE_HAS_audio)
    return()
endif()

add_library(nane_weather_audio INTERFACE)
target_include_directories(nane_weather_audio INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(nane_weather_audio INTERFACE nane::render nane::engine)
nane_register_frame_plugin(nane_weather_audio weather_audio.hpp nane::WeatherAudio)
