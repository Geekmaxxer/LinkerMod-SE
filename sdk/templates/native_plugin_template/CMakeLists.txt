cmake_minimum_required(VERSION 3.20)
project(lmse_native_plugin_template LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR "LinkerMod-SE plugins must target 32-bit x86 (Win32). Configure with: cmake -A Win32 ...")
endif()

add_library(my_lmse_plugin SHARED
    src/plugin_main.cpp
)

target_compile_features(my_lmse_plugin PRIVATE cxx_std_20)
target_include_directories(my_lmse_plugin PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
)

if(MSVC)
    target_compile_options(my_lmse_plugin PRIVATE /W4 /MT$<$<CONFIG:Debug>:d>)
endif()
