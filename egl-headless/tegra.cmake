# Toolchain file for Tegra 2: cmake -DCMAKE_TOOLCHAIN_FILE=tegra.cmake
# TEGRA_TRIPLE selects the C library: armv7l-unknown-linux-musleabihf (default)
# or armv7l-unknown-linux-gnueabihf, needed to link against the L4T blobs.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR armv7l)

if(NOT TEGRA_TRIPLE)
    set(TEGRA_TRIPLE "armv7l-unknown-linux-musleabihf")
endif()
# The compiler checks re-read this file, make them use the same triple.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES TEGRA_TRIPLE)
set(CMAKE_C_COMPILER "${TEGRA_TRIPLE}-clang")
# Tegra 2 has no NEON and only 16 double-precision VFP registers.
set(CMAKE_C_FLAGS_INIT "-mcpu=cortex-a9 -mfpu=vfpv3-d16 -mfloat-abi=hard")
# The clang toolchain links libunwind even into C programs that don't use it.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-Wl,--as-needed")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-Wl,--as-needed")