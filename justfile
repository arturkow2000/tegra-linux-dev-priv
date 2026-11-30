set unstable
set lists

kernel_common_flags := [
    "HOSTCC=x86_64-unknown-linux-gnu-clang",
    "ARCH=arm",
    "LLVM=1"
]

[arg("debug", long, value="true", help="Build kernel with additional debug features enabled")]
kernel-build debug="false":
    #!/usr/bin/env nu
    let nproc = sys cpu | length
    let cfg_path = [ "cfg" (if {{ debug }} { "debug" } else { "standard" }) ] | path join
    if not ($cfg_path | path exists) {
        error make {
            msg: $"($cfg_path) not found"
        }
    }
    let cfg_path_abs = $cfg_path | path expand

    # Use sccache only when the cache directory is actually mounted.
    let cc_flags = if ($env.SCCACHE_DIR? | default "" | path exists) {
        [ "CC=sccache clang" ]
    } else {
        print -e "warning: SCCACHE_DIR not available, building without sccache"
        []
    }

    # current rust caching is broken with linux build:
    # CannotCache(more than one --emit)

    cd external/linux

    let build_dir = if {{ debug }} { [ (pwd) build-debug ] } else { [ (pwd) build ] } | path join
    if not ($build_dir | path exists) {
        mkdir --fail-if-exists $build_dir
        cp $cfg_path_abs ([ $build_dir ".config" ] | path join)
        make $"O=($build_dir)" -j $nproc {{ kernel_common_flags }} olddefconfig
    }
    make $"O=($build_dir)" -j $nproc {{ kernel_common_flags }} ...$cc_flags all compile_commands.json

## Drop the sccache wrapper so clangd sees clang as the compiler.
#let ccdb = [ $build_dir compile_commands.json ] | path join
#open $ccdb
#| update command {|e| $e.command | str replace -r '^sccache ' '' }
#| to json --indent 2
#| save --force $ccdb

# Build the out-of-tree nvhost-compat module against the kernel build
[arg("debug", long, value="true", help="Build against the debug kernel build")]
nvhost-build debug="false":
    #!/usr/bin/env nu
    let build_dir = [ (pwd) external linux (if {{ debug }} { "build-debug" } else { "build" }) ] | path join
    make -C external/linux $"O=($build_dir)" -j (sys cpu | length) {{ kernel_common_flags }} $"M=(pwd)/nvhost-compat" modules

# Copy nvhost-compat to the device and (re)load it
[arg("host", long, help="Device to load onto (default: $TEGRA_HOST or root@192.168.0.163)")]
nvhost-load host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_HOST? | default root@192.168.0.163 }
    scp nvhost-compat/nvhost_compat.ko $"($host):/tmp/"
    ssh $host "rmmod nvhost_compat 2>/dev/null; insmod /tmp/nvhost_compat.ko && dmesg | tail -n 5"

# Build the nvhost-compat ABI test (static, nolibc) and run it on the device
[arg("host", long, help="Device to run on (default: $TEGRA_HOST or root@192.168.0.163)")]
nvhost-test host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_HOST? | default root@192.168.0.163 }
    # nolibc needs the kernel's uapi headers, built in their own directory so
    # that this can run alongside a kernel build
    make -s -C external/linux O=build-headers {{ kernel_common_flags }} headers
    (clang --target=armv7a-linux-gnueabihf -Os -static -nostdlib -fno-stack-protector -fuse-ld=lld -Wall
        -I external/linux/tools/include/nolibc -I external/linux/build-headers/usr/include -include nolibc.h
        nvhost-compat/test/nvmap_test.c -o nvhost-compat/test/nvmap_test)
    scp nvhost-compat/test/nvmap_test $"($host):/tmp/"
    ssh $host /tmp/nvmap_test

# List new patches on a lore list touching given paths (default: linux-tegra, drivers/soc/tegra/pmc.c)
[positional-arguments]
lore-scan *args:
    nu scripts/lore-scan.nu "$@"
