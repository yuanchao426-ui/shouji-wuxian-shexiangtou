cmake_minimum_required(VERSION 3.20)
project(WiCamNative LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 1. DirectShow Virtual Camera
add_library(WiCamCam SHARED
    WicamCam.h
    WicamCam.cpp
    SharedMem.h
    WicamCam.def
)

target_compile_definitions(WiCamCam PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(WiCamCam PRIVATE
    strmiids
    ole32
    oleaut32
    uuid
    advapi32
    winmm
)

# 2. Windows Media Foundation H.264 Decoder Helper
add_library(WiCamDecoder SHARED
    WicamDecoder.cpp
)

target_compile_definitions(WiCamDecoder PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
)

target_link_libraries(WiCamDecoder PRIVATE
    mfplat
    mfuuid
    wmcodecdspuuid
    strmiids
    uuid
    ole32
)

if(MSVC)
    target_compile_options(WiCamCam PRIVATE /W3 /O2 /EHsc /utf-8 /MT)
    target_compile_options(WiCamDecoder PRIVATE /W3 /O2 /EHsc /utf-8 /MT)
endif()
