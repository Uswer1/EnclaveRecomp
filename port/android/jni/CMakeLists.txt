cmake_minimum_required(VERSION 3.22)
project(enclave_port C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Everything except platform_android.c and render_gles.c is the same portable C
# the Windows harness uses: static-recompiler output, PE loader, Win32 shim and
# the interpreter-free dispatcher.
set(SREC     ${CMAKE_CURRENT_SOURCE_DIR}/../../../srec)
set(GEN      ${SREC}/out_gen)
set(RT       ${SREC}/runtime)
set(WIN32DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../win32)
set(RECOMPT  ${SREC}/out_arm64)

file(GLOB RECOMPILED ${RECOMPT}/*.c)
file(GLOB WIN32_SRC
     ${WIN32DIR}/src/kernel32.c
     ${WIN32DIR}/src/user32.c
     ${WIN32DIR}/src/os_port.c)

add_library(enclave_core STATIC
    ${RT}/srec_core.c
    ${RT}/fpu.c
    ${RT}/fpu_sse.c
    ${RT}/fpu_ext.c
    ${RT}/loader.c
    ${RT}/mini.c
    ${WIN32_SRC}
    ${GEN}/imports_gen.c
    ${GEN}/modules_gen.c
    ${GEN}/win32_missing.c
    ${RECOMPILED}
)

target_include_directories(enclave_core PRIVATE
    ${RT} ${GEN} ${WIN32DIR}/include ${RECOMPT})
target_compile_definitions(enclave_core PRIVATE SREC_EXTERNAL_LIBC)

add_library(enclave_port SHARED
    platform_android.c
    render_gles.c
)
target_include_directories(enclave_port PRIVATE ${RT} ${GEN} ${WIN32DIR}/include)
target_link_libraries(enclave_port enclave_core android log GLESv3 EGL)

set_target_properties(enclave_port PROPERTIES C_VISIBILITY_PRESET hidden)