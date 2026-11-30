cmake_minimum_required(VERSION 3.20)
project(egl_headless C)

set(KHRONOS_INCLUDE_DIR "$ENV{KHRONOS_INCLUDE_DIR}" CACHE PATH
    "Khronos EGL/GLES2 headers (default: $KHRONOS_INCLUDE_DIR)")
set(NVIDIA_LIB_DIR "" CACHE PATH
    "Directory with the L4T libEGL.so.1, libGLESv2.so.2 and their dependencies")

if(NOT EXISTS "${KHRONOS_INCLUDE_DIR}/EGL/egl.h")
    message(FATAL_ERROR "EGL/egl.h not found, set KHRONOS_INCLUDE_DIR")
endif()
foreach(lib libEGL.so.1 libGLESv2.so.2)
    if(NOT EXISTS "${NVIDIA_LIB_DIR}/${lib}")
        message(FATAL_ERROR "${NVIDIA_LIB_DIR}/${lib} not found, set NVIDIA_LIB_DIR")
    endif()
endforeach()

# Programs linked straight against the NVIDIA libEGL and libGLESv2
foreach(app egl-headless triangle window)
    add_executable(${app})
    target_include_directories(${app} PRIVATE "${KHRONOS_INCLUDE_DIR}")
    target_compile_options(${app} PRIVATE -Wall -Wextra)
    # The blobs have SONAMEs, so linking by path records just the SONAME.
    target_link_libraries(${app} PRIVATE
        "${NVIDIA_LIB_DIR}/libEGL.so.1"
        "${NVIDIA_LIB_DIR}/libGLESv2.so.2")
    # The blobs pull in more NVIDIA libraries (libnvrm, libnvos, ...) and
    # libX11, which the linker must be able to see. The device's loader finds
    # them at runtime.
    target_link_options(${app} PRIVATE "-Wl,-rpath-link,${NVIDIA_LIB_DIR}")
    # It runs on the device, a RUNPATH into this machine's tree is useless there.
    set_target_properties(${app} PROPERTIES SKIP_BUILD_RPATH ON)
endforeach()
target_sources(egl-headless PRIVATE main.c)
target_sources(triangle PRIVATE triangle.c)
target_sources(window PRIVATE window.c)

# Headless libnvwsi.so replacing the L4T one, which needs NVIDIA's X driver.
# Deployed to its own directory, ahead of the blobs in LD_LIBRARY_PATH.
add_library(nvwsi SHARED nvwsi-null/nvwsi.c)
target_compile_options(nvwsi PRIVATE -Wall -Wextra -fvisibility=hidden)
# libnvrm for the window buffers, libnvrm_graphics for fences
target_link_libraries(nvwsi PRIVATE
    "${NVIDIA_LIB_DIR}/libnvrm.so"
    "${NVIDIA_LIB_DIR}/libnvrm_graphics.so")
target_link_options(nvwsi PRIVATE "-Wl,-rpath-link,${NVIDIA_LIB_DIR}")
set_target_properties(nvwsi PROPERTIES
    OUTPUT_NAME nvwsi
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/nvwsi-null"
    SKIP_BUILD_RPATH ON)
