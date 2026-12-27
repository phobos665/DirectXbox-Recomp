# audio_output_silence -- the XAudio2 host audio output adds nothing of its own
# to silence, and its I3DL2 room is heard when a title describes one. Always
# muted (the meter reads the mix before the master's volume). Prints SKIP and
# passes when the machine has no audio device.

add_executable(audio_output_silence audio_output_silence.c
    ${CMAKE_SOURCE_DIR}/src/hle/audio_output_xaudio2.cpp
    ${CMAKE_SOURCE_DIR}/src/hle/audio_speakers.c
    ${CMAKE_SOURCE_DIR}/src/hle/audio_health.c)
target_include_directories(audio_output_silence PRIVATE
    ${CMAKE_SOURCE_DIR}/src/hle ${CMAKE_SOURCE_DIR}/src)
if(MSVC)
    target_link_libraries(audio_output_silence PRIVATE xaudio2 ole32)
else()
    target_link_libraries(audio_output_silence PRIVATE xaudio2_9 ole32)
endif()
add_test(NAME audio_output_silence COMMAND audio_output_silence)
