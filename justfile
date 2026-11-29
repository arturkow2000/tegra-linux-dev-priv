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

# List new patches on a lore list touching given paths (default: linux-tegra, drivers/soc/tegra/pmc.c)
[positional-arguments]
lore-scan *args:
    nu scripts/lore-scan.nu "$@"
