cmake_minimum_required(VERSION 3.24)
project(OnlyMe VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/W4 /wd4324 /permissive- /utf-8 /EHsc)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX UNICODE _UNICODE)
endif()

# Locate bundled official ONNX Runtime CPU SDK
set(ONNXRUNTIME_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime-win-x64-1.19.2" CACHE PATH "ONNX Runtime SDK root")
if(NOT EXISTS "${ONNXRUNTIME_ROOT}/include/onnxruntime_cxx_api.h")
    message(FATAL_ERROR "ONNX Runtime C++ SDK not found at ${ONNXRUNTIME_ROOT}")
endif()

# 1. Core stateful audio engine (platform-independent + Windows DPAPI profile store)
add_library(onlyme_engine STATIC
    engine/src/resampler.cpp
    engine/src/dsp_utils.cpp
    engine/src/speech_gate.cpp
    engine/src/wav_io.cpp
    engine/src/ab_recorder.cpp
    engine/src/profile_store.cpp
    engine/src/pipeline.cpp
)
target_include_directories(onlyme_engine PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/engine/include"
)
if(WIN32)
    target_link_libraries(onlyme_engine PUBLIC crypt32 shell32 ole32 psapi)
endif()

# 2. Windows WASAPI backend, CPU Sets topology, and P1 diagnostic recorder
if(WIN32)
    add_library(onlyme_windows STATIC
        windows/src/cpu_sets.cpp
        windows/src/wasapi_devices.cpp
        windows/src/wasapi_stream.cpp
        windows/src/diagnose.cpp
    )
    target_include_directories(onlyme_windows PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/windows/include"
    )
    target_link_libraries(onlyme_windows PUBLIC
        onlyme_engine
        ole32
        mmdevapi
        avrt
        winmm
        ksuser
    )
endif()

# 3. Streaming ONNX Target Speaker Extraction models (VoxLock Apache-2.0 + Scicom/Agent10 eval)
add_library(onlyme_models STATIC
    models/src/sha256.cpp
    models/src/model_manifest.cpp
    models/src/ort_runtime.cpp
    models/src/stft.cpp
    models/src/speaker_verifier.cpp
    models/src/voxlock_extractor.cpp
    models/src/native48_extractor.cpp
    models/src/scicom_extractor.cpp
)
target_include_directories(onlyme_models PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/models/include"
    "${ONNXRUNTIME_ROOT}/include"
)
target_link_libraries(onlyme_models PUBLIC
    onlyme_engine
    "${ONNXRUNTIME_ROOT}/lib/onnxruntime.lib"
)

# Helper function to copy onnxruntime.dll beside executables
function(onlyme_copy_ort_dll target_name)
    if(WIN32)
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${ONNXRUNTIME_ROOT}/lib/onnxruntime.dll"
                "$<TARGET_FILE_DIR:${target_name}>/onnxruntime.dll"
        )
    endif()
endfunction()

# 4. Unit & fault-injection tests
enable_testing()
add_executable(onlyme_tests tests/test_engine.cpp)
target_link_libraries(onlyme_tests PRIVATE onlyme_engine onlyme_models)
if(WIN32)
    target_link_libraries(onlyme_tests PRIVATE onlyme_windows)
endif()
onlyme_copy_ort_dll(onlyme_tests)
add_test(NAME onlyme_tests COMMAND onlyme_tests)
set_tests_properties(onlyme_tests PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

add_executable(onlyme_bridge_tests driver/tests/bridge_tests.cpp)
add_test(NAME onlyme_bridge_tests COMMAND onlyme_bridge_tests)

# 5. CLI executable: onlyme.exe (devices, diagnose, enroll, replay, run, stats)
if(WIN32)
    add_executable(onlyme tools/onlyme_cli/main.cpp app/onlyme_tray/onlyme.rc)
    target_link_libraries(onlyme PRIVATE onlyme_engine onlyme_windows onlyme_models)
    onlyme_copy_ort_dll(onlyme)

    # 6. Minimal native Win32 Tray app: onlyme-tray.exe
    add_executable(onlyme-tray WIN32 app/onlyme_tray/main.cpp app/onlyme_tray/onlyme.rc)
    target_link_libraries(onlyme-tray PRIVATE onlyme_engine onlyme_windows onlyme_models comctl32 shell32 user32 gdi32 comdlg32)
    onlyme_copy_ort_dll(onlyme-tray)

    # Portable distribution contains the user-mode app and redistributable models only.
    add_executable(OnlyMePortable WIN32 app/onlyme_tray/main.cpp app/onlyme_tray/onlyme.rc)
    target_compile_definitions(OnlyMePortable PRIVATE ONLYME_PUBLIC_BUILD=1)
    target_link_libraries(OnlyMePortable PRIVATE onlyme_engine onlyme_windows onlyme_models comctl32 shell32 user32 gdi32 comdlg32)
    onlyme_copy_ort_dll(OnlyMePortable)
endif()
