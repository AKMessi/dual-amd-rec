cmake_minimum_required(VERSION 3.24)

project(DualAMDRec
    VERSION 2.4.0
    DESCRIPTION "Lightweight zero-compositor, zero-hook dual-AMD Windows 11 game recorder"
    LANGUAGES CXX
)

if(NOT WIN32)
    message(FATAL_ERROR "DualAMDRec targets Windows 11 x64 only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

include(FetchContent)

# Allow optional local override (-DAMF_INCLUDE_DIR=...) for offline builds;
# otherwise fetch official AMD AMF headers directly from GPUOpen GitHub.
set(AMF_INCLUDE_DIR "" CACHE PATH "Optional path to existing AMF amf/public/include directory")

if(AMF_INCLUDE_DIR STREQUAL "")
    find_package(Git REQUIRED)
    FetchContent_Declare(
        amf_headers
        DOWNLOAD_COMMAND
            "${CMAKE_COMMAND}" -E rm -rf <SOURCE_DIR>
            COMMAND "${GIT_EXECUTABLE}" clone --depth 1 --filter=blob:none --sparse --branch v1.5.3
                https://github.com/GPUOpen-LibrariesAndSDKs/AMF.git <SOURCE_DIR>
            COMMAND "${GIT_EXECUTABLE}" -C <SOURCE_DIR> sparse-checkout set amf/public/include
        UPDATE_COMMAND ""
    )
    FetchContent_MakeAvailable(amf_headers)
    set(DUALAMDREC_AMF_INCLUDE_DIR "${amf_headers_SOURCE_DIR}/amf/public/include")
else()
    set(DUALAMDREC_AMF_INCLUDE_DIR "${AMF_INCLUDE_DIR}")
endif()

if(NOT EXISTS "${DUALAMDREC_AMF_INCLUDE_DIR}/core/Factory.h")
    message(FATAL_ERROR "AMF headers not found at: ${DUALAMDREC_AMF_INCLUDE_DIR}")
endif()

add_executable(DualAMDRec
    src/main.cpp
    src/recorder.cpp
    src/gpu/gpu_enumerator.cpp
    src/amf/amf_runtime.cpp
    src/amf/amf_encoder.cpp
    src/capture/bgra_to_nv12_shader.cpp
    src/capture/desktop_capture.cpp
    src/audio/aac_encoder.cpp
    src/audio/audio_mixer.cpp
    src/audio/wasapi_capture.cpp
    src/audio/wasapi_mic_capture.cpp
    src/mux/nal_parser.cpp
    src/mux/mkv_muxer.cpp
    src/mux/mp4_muxer.cpp
    src/net/rtmp_publisher.cpp
)

target_include_directories(DualAMDRec
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_include_directories(DualAMDRec
    SYSTEM PRIVATE
        "${DUALAMDREC_AMF_INCLUDE_DIR}"
)

target_compile_definitions(DualAMDRec
    PRIVATE
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
        _WIN32_WINNT=0x0A00
)

if(MSVC)
    target_compile_options(DualAMDRec
        PRIVATE
            /W4
            /permissive-
            /EHsc
            /Zc:__cplusplus
            /utf-8
            $<$<CONFIG:Release>:/O2 /Oi /GL>
    )
    target_link_options(DualAMDRec
        PRIVATE
            $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
endif()

target_link_libraries(DualAMDRec
    PRIVATE
        d3d11
        dxgi
        d3dcompiler
        winmm
        ole32
        avrt
        mmdevapi
        mfplat
        mfuuid
        wmcodecdspuuid
        user32
        advapi32
        ws2_32
        secur32
)

set_target_properties(DualAMDRec PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)
