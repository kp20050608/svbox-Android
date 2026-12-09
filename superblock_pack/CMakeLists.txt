cmake_minimum_required(VERSION 3.5.0)
project(SvboxSuperblockPack LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Independent freestanding zero-libc signed ARM64 pre-signed superblock module.
# Can be shipped inside the main HAP (libs/arm64/libsvbox_superblocks.so) OR
# upgraded independently via a dedicated HarmonyOS HSP module without modifying
# libsvbox_hybrid_bridge.so or svbox.
add_executable(svbox_superblocks
    src/pack_entry.cpp
    src/ota_rules.cpp
    src/loop_kernels.cpp
    src/musttail_engine.cpp
)

set_target_properties(svbox_superblocks PROPERTIES
    PREFIX "lib"
    SUFFIX ".so"
)

if(DEFINED CMAKE_LIBRARY_OUTPUT_DIRECTORY AND NOT "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}" STREQUAL "")
    set_target_properties(svbox_superblocks PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
    )
endif()

target_include_directories(svbox_superblocks PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_definitions(svbox_superblocks PRIVATE
    SVBOX_SUPERBLOCK_PACK_FREESTANDING=1
)

target_compile_options(svbox_superblocks PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-O3 -march=armv8-a+crypto -fPIE -fvisibility=hidden -ffixed-x18 -mno-outline-atomics -fno-stack-protector -fno-exceptions -fno-rtti -ffreestanding -fno-builtin>
    $<$<COMPILE_LANGUAGE:ASM>:-fPIE>
)

target_link_options(svbox_superblocks PRIVATE
    -nostdlib -pie -Wl,--no-dynamic-linker -Wl,-Bsymbolic -Wl,-e,_start_superblocks -Wl,--gc-sections -Wl,-z,max-page-size=4096 -Wl,--as-needed
)
