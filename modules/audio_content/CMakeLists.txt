target_sources(nane_engine PRIVATE cooked_audio_asset.cpp sound_cue_io.cpp audio_spatial.cpp miniaudio_impl.c)
target_include_directories(nane_engine SYSTEM PRIVATE "${miniaudio_SOURCE_DIR}")
set_source_files_properties(miniaudio_impl.c TARGET_DIRECTORY nane_engine PROPERTIES
    COMPILE_OPTIONS "$<IF:$<C_COMPILER_ID:MSVC>,/W0,-w>")
if(NOT NANE_HAS_audio)
    set_source_files_properties(miniaudio_impl.c cooked_audio_asset.cpp TARGET_DIRECTORY nane_engine
        PROPERTIES COMPILE_DEFINITIONS MA_NO_DEVICE_IO)
endif()
