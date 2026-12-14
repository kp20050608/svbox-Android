cmake_minimum_required(VERSION 3.5.0)
project(SvboxAndroid LANGUAGES C CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Layer 2: decoupled, Android-agnostic HarmonyOS host bridge
add_subdirectory(
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../ohos_bridge
    ${CMAKE_CURRENT_BINARY_DIR}/ohos_bridge
)

# Layer 2b: Pure ARM64 instruction decoder, FP/SIMD executor & Wasm DBT compiler
add_subdirectory(
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../arm64_jit_core
    ${CMAKE_CURRENT_BINARY_DIR}/arm64_jit_core
)

# Layer 2c: Independent pre-signed superblock pack (libsvbox_superblocks.so)
add_subdirectory(
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../superblock_pack
    ${CMAKE_CURRENT_BINARY_DIR}/superblock_pack
)

# Layer 3: thin Android 14 compatibility runtime + ArkTS NAPI binding
set(SVBOX_BUILTIN_DAEMONS
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../binderd/svbox_binderd.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../propd/svbox_propd.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../netd/svbox_netd.c
)
set_source_files_properties(${SVBOX_BUILTIN_DAEMONS} PROPERTIES COMPILE_DEFINITIONS "SVBOX_DAEMON_LIB=1")

set(SVBOX_NET_DAEMON_SRCS
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../svbox/tools/net/svbox_net.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../svbox/tools/net/tcp_stack.c
)
set_source_files_properties(
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../svbox/tools/net/svbox_net.c
    PROPERTIES COMPILE_DEFINITIONS "main=svbox_net_main"
)

add_library(entry SHARED
    napi_init.cpp
    android_runtime.cpp
    daemon_manager.cpp
    exec_tier_probe.cpp
    host_benchmark.cpp
    host_bench_runner.cpp
    hybrid_jit_server.cpp
    shared_app_pool.cpp
    userspace_exec.cpp
    userspace_exec_tramp.S
    xz_tiny.cpp
    ${SVBOX_BUILTIN_DAEMONS}
    ${SVBOX_NET_DAEMON_SRCS}
)
set_source_files_properties(host_bench_runner.cpp PROPERTIES COMPILE_OPTIONS "-march=armv8-a+crypto")

# Freestanding zero-libc signed ARM64 guest bridge for Hybrid JIT mode
add_executable(svbox_hybrid_bridge
    hybrid_runtime/bridge_entry.cpp
    hybrid_runtime/hybrid_linker.cpp
    hybrid_runtime/libc_fastpath.cpp
    hybrid_runtime/arena_alloc.cpp
    hybrid_runtime/ir_page_cache.cpp
    hybrid_runtime/asm_helpers.cpp
    hybrid_runtime/superblock_loader.cpp
    hybrid_runtime/asm_exec_core.S
    hybrid_runtime/native_call_tramp.S
    hybrid_runtime/tramp_pool.S
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../arm64_jit_core/src/arm64_fp_simd.cpp
)
set_target_properties(svbox_hybrid_bridge PROPERTIES
    PREFIX "lib"
    SUFFIX ".so"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
)
target_include_directories(svbox_hybrid_bridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/hybrid_runtime
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../arm64_jit_core/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../superblock_pack/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../svbox/src/payload/include
)
target_compile_definitions(svbox_hybrid_bridge PRIVATE
    SVBOX_HYBRID_BRIDGE_FREESTANDING=1
)
target_compile_options(svbox_hybrid_bridge PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-O3 -fPIE -fvisibility=hidden -ffixed-x18 -fno-stack-protector -fno-exceptions -fno-rtti -ffreestanding -fno-builtin>
    $<$<COMPILE_LANGUAGE:ASM>:-fPIE>
)
target_link_options(svbox_hybrid_bridge PRIVATE
    -nostdlib -pie -Wl,--no-dynamic-linker -Wl,-Bsymbolic -Wl,-e,_start_bridge -Wl,--gc-sections -Wl,-z,max-page-size=4096 -Wl,--as-needed
)

# Freestanding zero-libc ARM64 PIE microbenchmark binary packaged & signed alongside libentry.so
add_executable(svbox_bench_guest svbox_bench_guest.cpp)
set_target_properties(svbox_bench_guest PROPERTIES
    PREFIX "lib"
    SUFFIX ".so"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_LIBRARY_OUTPUT_DIRECTORY}"
)
target_compile_options(svbox_bench_guest PRIVATE
    -O2 -fPIE -fno-stack-protector -fno-exceptions -fno-rtti
    -ffreestanding -march=armv8-a+crypto
)
target_link_options(svbox_bench_guest PRIVATE
    -nostdlib -pie -Wl,--no-dynamic-linker -Wl,-e,_start -Wl,--gc-sections -Wl,-z,max-page-size=4096
)

if(DEFINED SVBOX_PHONE_TARGET AND SVBOX_PHONE_TARGET)
    target_compile_definitions(entry PRIVATE SVBOX_PHONE_TARGET=1)
endif()
if(DEFINED SVBOX_PHONE_LOCAL_WCM_TEST AND SVBOX_PHONE_LOCAL_WCM_TEST)
    target_compile_definitions(entry PRIVATE SVBOX_PHONE_LOCAL_WCM_TEST=1)
endif()
if(DEFINED SVBOX_ZERO_WCM_TEST AND SVBOX_ZERO_WCM_TEST)
    target_compile_definitions(entry PRIVATE SVBOX_ZERO_WCM_TEST=1)
endif()

target_include_directories(entry PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../gpu/ohos_host
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../svbox/src/payload/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../svbox/tools/net
)

target_link_libraries(entry PUBLIC
    ohos_bridge
    arm64_jit_core
    libace_napi.z.so
    libace_ndk.z.so
    libhilog_ndk.z.so
    libchild_process.so
    libipc_capi.so
    libnative_window.so
    z
    dl
)
