cmake_minimum_required(VERSION 3.5.0)
project(arm64_jit_core LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(arm64_jit_core STATIC
    src/arm64_decoder.cpp
    src/arm64_fp_simd.cpp
    src/wasm_cache.cpp
    src/wasm_dbt_compiler.cpp
    src/wasm_aot_compiler.cpp
)

target_include_directories(arm64_jit_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(arm64_jit_core PRIVATE -O3 -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(arm64_jit_core PUBLIC pthread)
