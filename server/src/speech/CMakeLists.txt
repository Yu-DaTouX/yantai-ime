# Keep the CPU backend and its dependencies private to the dictation process.
set(runtime "${CMAKE_CURRENT_BINARY_DIR}/runtime")
file(MAKE_DIRECTORY "${runtime}")
function(speech_fetch name url digest)
    set(path "${runtime}/${name}")
    if(EXISTS "${path}")
        file(SHA256 "${path}" actual)
        if(actual STREQUAL digest)
            return()
        endif()
    endif()
    file(DOWNLOAD "${url}" "${path}" TLS_VERIFY ON EXPECTED_HASH SHA256=${digest} TIMEOUT 120)
endfunction()
speech_fetch(transcribe.h https://raw.githubusercontent.com/handy-computer/transcribe.cpp/v0.6.0/include/transcribe.h
    0805c6208f32446bb9fea011861062c6557ca035c9d939146dd42b0c0a5b7312)
speech_fetch(vad.h https://raw.githubusercontent.com/handy-computer/transcribe.cpp/v0.6.0/include/transcribe/vad.h
    fcb983bfac0b1c70e96df936503b62b41a16453363e2280e408e2489a2f32f9a)
# Fixed CPU voice detector (MIT, see package/licenses/LICENSE.silero_vad), not an ASR model.
speech_fetch(silero-vad-v6.2-F32.gguf https://huggingface.co/handy-computer/silero-vad-v6.2-gguf/resolve/97bbd75179f535e4708bccdf61e9278b8b60dfc7/silero-vad-v6.2-F32.gguf
    0d871a800c420fdd5d1b17a3aea4296d1c39608f0ff4a9295eb76457eb1c88e6)
speech_fetch(lib.tgz https://registry.npmjs.org/@transcribe-cpp/win32-x64-cpu-vulkan/-/win32-x64-cpu-vulkan-0.6.0.tgz
    bcd2bbfd93ea881e388c49965fc43f89d003d25d03bb1de6c1965e9d8119502c)
if(NOT EXISTS "${runtime}/package/transcribe.dll")
    file(ARCHIVE_EXTRACT INPUT "${runtime}/lib.tgz" DESTINATION "${runtime}")
endif()
file(GLOB libraries "${runtime}/package/ggml-cpu-*.dll" "${runtime}/package/ggml-base.dll"
    "${runtime}/package/ggml.dll" "${runtime}/package/transcribe.dll")
add_library(speech_engine STATIC recognition.cpp activity.cpp)
target_include_directories(speech_engine PRIVATE "${runtime}")
target_link_libraries(speech_engine PRIVATE nlohmann_json::nlohmann_json bcrypt)
add_executable(MetasequoiaImeSpeech WIN32 panel.cpp ../utils/ime_paths.cpp)
target_include_directories(MetasequoiaImeSpeech PRIVATE "${CMAKE_BINARY_DIR}/vcpkg_installed/x64-windows/include")
target_link_libraries(MetasequoiaImeSpeech PRIVATE speech_engine d2d1 dwrite winmm)
set_target_properties(MetasequoiaImeSpeech PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>/speech")
add_custom_command(TARGET MetasequoiaImeSpeech POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${libraries} "${runtime}/silero-vad-v6.2-F32.gguf" "$<TARGET_FILE_DIR:MetasequoiaImeSpeech>"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${runtime}/package/licenses" "$<TARGET_FILE_DIR:MetasequoiaImeSpeech>/licenses" VERBATIM)
if(BUILD_TESTING)
    add_executable(SpeechProbe EXCLUDE_FROM_ALL probe.cpp)
    target_link_libraries(SpeechProbe PRIVATE speech_engine)
    add_dependencies(SpeechProbe MetasequoiaImeSpeech)
    set_target_properties(SpeechProbe PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/speech-tests/$<CONFIG>")
endif()
