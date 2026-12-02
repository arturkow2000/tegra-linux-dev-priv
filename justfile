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

# Build the nvhost-compat ABI tests (static, nolibc) and run them on the device
[arg("host", long, help="Device to run on (default: $TEGRA_HOST or root@192.168.0.163)")]
nvhost-test host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_HOST? | default root@192.168.0.163 }
    # nolibc needs the kernel's uapi headers, built in their own directory so
    # that this can run alongside a kernel build; Tegra 2 has no NEON;
    # -fno-builtin: no printf() to puts() rewrite, nolibc has no puts()
    make -s -C external/linux O=build-headers {{ kernel_common_flags }} headers
    for t in [ nvmap_test dmabuf_test ] {
        (clang --target=armv7a-linux-gnueabihf -mcpu=cortex-a9 -mfpu=vfpv3-d16 -Os -static -nostdlib -fno-stack-protector -fno-builtin -fuse-ld=lld -Wall
            -I external/linux/tools/include/nolibc -I external/linux/build-headers/usr/include -include nolibc.h
            $"nvhost-compat/test/($t).c" -o $"nvhost-compat/test/($t)")
    }
    scp nvhost-compat/test/nvmap_test nvhost-compat/test/dmabuf_test $"($host):/tmp/"
    let card = ssh $host "ls /dev/dri/card* | head -n 1" | str trim
    ssh $host $"/tmp/nvmap_test && /tmp/dmabuf_test ($card)"

# The blobs go to ~/l4t/lib on the device, never a system location, with the
# EGL proxy in ~/l4t/egl and the headless libnvwsi.so in ~/l4t/wsi in front of
# them, and its GBM backend for Mesa's libgbm in ~/l4t/gbm.
#
# Build egl-headless and deploy it with the L4T blobs to the device's unprivileged user
[arg("host", long, help="Device and user to deploy to (default: $TEGRA_TEST_HOST or maia@192.168.0.163)")]
egl-deploy host="":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_TEST_HOST? | default maia@192.168.0.163 }
    let rsh = "ssh -o IdentitiesOnly=yes -i scripts/maia_ed25519"
    let libs = [ (pwd) external l4t-drivers usr lib ] | path join
    # debug build: release ones log nothing
    cargo build -p nvhook --target tegra20-unknown-linux-gnueabihf.json -Zbuild-std=std,panic_abort -Zjson-target-spec
    let nvhook = [ (pwd) target tegra20-unknown-linux-gnueabihf debug libnvhook.so ] | path join
    if not ("egl-headless/build/build.ninja" | path exists) {
        (cmake -S egl-headless -B egl-headless/build -G Ninja
            -DCMAKE_TOOLCHAIN_FILE=tegra.cmake
            -DTEGRA_TRIPLE=armv7l-unknown-linux-gnueabihf
            $"-DNVIDIA_LIB_DIR=($libs)" $"-DNVHOOK_LIBRARY=($nvhook)")
    } else {
        cmake egl-headless/build $"-DNVHOOK_LIBRARY=($nvhook)"
    }
    # wl-dmabuf links against the device's own libwayland-client
    rsync -aL --mkpath -e $rsh $"($host):/usr/lib/libwayland-client.so.0" $"($host):/usr/lib/libwayland-egl.so.1" egl-headless/build/sysroot/
    cmake --build egl-headless/build
    rsync -a --mkpath -e $rsh $"($libs)/" $"($host):l4t/lib/"
    rsync -a -e $rsh egl-headless/build/egl-headless egl-headless/build/triangle egl-headless/build/window egl-headless/build/platform egl-headless/build/dmabuf $"($host):l4t/"
    rsync -a --mkpath -e $rsh egl-headless/build/egl-proxy/libEGL.so.1 $nvhook $"($host):l4t/egl/"
    rsync -a -e $rsh egl-headless/build/wl-dmabuf egl-headless/build/wl-egl egl-headless/nvgl $"($host):l4t/"
    rsync -a --mkpath -e $rsh egl-headless/build/nvwsi-null/libnvwsi.so $"($host):l4t/wsi/"
    rsync -a --mkpath -e $rsh egl-headless/build/gbm/tegra_gbm.so $"($host):l4t/gbm/"

# Build egl-headless and run it on the device as an unprivileged user with the L4T blobs
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.163)")]
[arg("strace", long, value="true", help="Run under strace, the trace is left in /tmp/egl.strace on the device")]
[arg("app", long, help="Program to run: egl-headless (default), triangle, window, platform or dmabuf")]
egl-test host="" strace="false" app="egl-headless": (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_TEST_HOST? | default maia@192.168.0.163 }
    let wrap = if {{ strace }} { "strace -f -o /tmp/egl.strace " } else { "" }
    # platform and dmabuf take the DRM card, the others no arguments
    let args = if "{{ app }}" in [ platform dmabuf ] {
        ssh -o IdentitiesOnly=yes -i scripts/maia_ed25519 $host "ls /dev/dri/card* | head -n 1" | str trim
    } else { "" }
    (ssh -o IdentitiesOnly=yes -i scripts/maia_ed25519 $host
        $"cd ~/l4t && GBM_BACKENDS_PATH=$HOME/l4t/gbm GBM_BACKEND=tegra LD_LIBRARY_PATH=$HOME/l4t/egl:$HOME/l4t/wsi:$HOME/l4t/lib ($wrap)./{{ app }} ($args)")

# Run the headless tests with the NVIDIA blobs on nvhook's emulated nvmap and nvhost, with no kernel module
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.163)")]
nvhook-test host="": (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_TEST_HOST? | default maia@192.168.0.163 }
    for app in [ egl-headless triangle window ] {
        let out = ssh -o IdentitiesOnly=yes -i scripts/maia_ed25519 $host $"cd ~/l4t && LD_LIBRARY_PATH=$HOME/l4t/egl:$HOME/l4t/wsi:$HOME/l4t/lib ./($app) 2>&1" | complete
        print $out.stdout
        if not ($out.stdout | str contains "PASS") {
            error make { msg: $"($app) failed" }
        }
    }

# Links against the device's own libdrm and libgbm, the NVIDIA libEGL and
# libGLESv2; needs the libdrm and gbm headers from the dev shell.
#
# It runs in a new logind session of the user on seat0, started over the root
# login, which takes the seat (and DRM master) from the compositor; the seat
# goes back to the previously active session when kmscube exits. See
# scripts/run-in-seat-session.sh.
#
# Build external/kmscube and run it on the device in a session of its own, with the L4T blobs
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.163)")]
[arg("strace", long, value="true", help="Run under strace, the trace is left in /tmp/kmscube.strace on the device")]
[arg("seconds", long, help="How long to let kmscube run (default: 10)")]
kmscube host="" strace="false" seconds="10" *args: (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_TEST_HOST? | default maia@192.168.0.163 }
    let rsh = "ssh -o IdentitiesOnly=yes -i scripts/maia_ed25519"
    let libs = [ (pwd) external l4t-drivers usr lib ] | path join
    let build = [ (pwd) external kmscube build-tegra ] | path join
    let sysroot = [ $build sysroot ] | path join
    for var in [ KHRONOS_INCLUDE_DIR LIBDRM_INCLUDE_DIR GBM_INCLUDE_DIR ] {
        if ($env | get -o $var) == null {
            error make { msg: $"($var) is not set, rebuild the dev container" }
        }
    }
    # link against exactly what runs on the device
    rsync -aL --mkpath -e $rsh $"($host):/usr/lib/libdrm.so.2" $"($host):/usr/lib/libgbm.so.1" $"($sysroot)/"
    # configured every time, so that the paths follow dev shell rebuilds
    do {
        let tc = [ (pwd) egl-headless tegra.cmake ] | path join
        # kmscube defines the same globals in several files; CFLAGS adds to
        # the toolchain's flags where CMAKE_C_FLAGS would replace them
        with-env { CFLAGS: "-fcommon" } { (cmake -S external/kmscube -B $build -G Ninja
            $"-DCMAKE_TOOLCHAIN_FILE=($tc)"
            -DTEGRA_TRIPLE=armv7l-unknown-linux-gnueabihf
            -DCMAKE_SKIP_RPATH=ON
            $"-DCMAKE_EXE_LINKER_FLAGS=-Wl,--as-needed -Wl,-rpath-link,($libs) -Wl,-rpath-link,($sysroot)"
            $"-DLIBDRM_INCLUDE_DIRS=($env.LIBDRM_INCLUDE_DIR)/libdrm;($env.LIBDRM_INCLUDE_DIR)"
            $"-DDRM_LIBRARY=($sysroot)/libdrm.so.2"
            $"-DLIBGBM_INCLUDE_DIRS=($env.GBM_INCLUDE_DIR)"
            $"-DGBM_LIBRARY=($sysroot)/libgbm.so.1"
            $"-DLIBEGL_INCLUDE_DIRS=($env.KHRONOS_INCLUDE_DIR)"
            $"-DEGL_LIBRARY=($libs)/libEGL.so.1"
            $"-DLIBGLES_INCLUDE_DIRS=($env.KHRONOS_INCLUDE_DIR)"
            $"-DGLES_LIBRARY=($libs)/libGLESv2.so.2"
            # FindLibM wants a directory with math.h, the compiler finds it anyway
            $"-DLIBM_INCLUDE_DIRS=($env.KHRONOS_INCLUDE_DIR)"
            $"-DLIBM_LIBRARIES=(armv7l-unknown-linux-gnueabihf-clang -print-file-name=libm.so)") }
    }
    cmake --build $build
    rsync -a -e $rsh $"($build)/kmscube" $"($host):l4t/"
    let user = $host | split row "@" | first
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    let wrap = if {{ strace }} { "strace -f -o /tmp/kmscube.strace " } else { "" }
    # this kmscube defaults to card0, use the device's card unless told otherwise
    let args = "{{ args }}"
    let args = if ($args =~ '(^|\s)(-D|--device)') { $args } else {
        let card = ssh $root "ls /dev/dri/card* | head -n 1" | str trim
        $"-D ($card) ($args)"
    }
    # NVWSI_DEBUG and NVWSI_DUMP are passed on, see egl-headless/nvwsi-null
    let wsi_env = [ NVWSI_DEBUG NVWSI_DUMP ] | where { |v| ($env | get -o $v) != null } | each { |v| $"($v)=($env | get $v) " } | str join
    # kmscube quits ("user interrupted!") once stdin is readable, which a pipe
    # from sleep makes it after the given time; timeout in case it hangs
    let limit = {{ seconds }} + 10
    let cmd = $"cd l4t && sleep {{ seconds }} | ($wsi_env)GBM_BACKENDS_PATH=$HOME/l4t/gbm GBM_BACKEND=tegra LD_LIBRARY_PATH=$HOME/l4t/egl:$HOME/l4t/wsi:$HOME/l4t/lib timeout ($limit) ($wrap)./kmscube ($args)"
    open --raw scripts/run-in-seat-session.sh | ssh $root $"sh -s -- ($user) sh -c '($cmd)'"

# A bare labwc (empty config dir, so no autostart or Tambora session setup)
# with a single client, foot by default, run in ~/l4t without the blob's
# environment; closing it ends the session. E.g. --client "./wl-dmabuf --nvmap"
# tests the dma-buf import, --client "./nvgl ./wl-egl" GL clients (nvgl sets
# up the blob's environment). It runs in a logind
# session of its own like kmscube, the main session gets the seat back after.
# --debug enables labwc's full logging, NVEGL_DEBUG, NVWSI_DEBUG,
# NVHOOK_SYNC_SUBMIT and NVHOOK_DISABLE (run on nvhost-compat) are passed
# on if set.
#
# Run labwc with the wlroots GLES2 renderer on the L4T blobs, in a session of its own
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.163)")]
[arg("debug", long, value="true", help="Run labwc with full logging (-d)")]
[arg("seconds", long, help="Stop labwc after this many seconds, 0 for no limit (default: 0); being stopped counts as success")]
[arg("client", long, help="The client labwc runs, in ~/l4t (default: foot)")]
labwc host="" debug="false" seconds="0" client="foot": (egl-deploy host)
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_TEST_HOST? | default maia@192.168.0.163 }
    let user = $host | split row "@" | first
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    let dbg_env = [ NVEGL_DEBUG NVWSI_DEBUG NVHOOK_SYNC_SUBMIT NVHOOK_DISABLE ] | where { |v| ($env | get -o $v) != null } | each { |v| $"($v)=($env | get $v) " } | str join
    let flags = if {{ debug }} { "-d" } else { "" }
    let limit = if {{ seconds }} > 0 { "timeout {{ seconds }} " } else { "" }
    # the client gets the plain environment, without the blob
    let foot = "env -u LD_LIBRARY_PATH -u GBM_BACKEND -u GBM_BACKENDS_PATH {{ client }}"
    let cmd = $"cd l4t && mkdir -p labwc-empty && ($dbg_env)LIBSEAT_BACKEND=logind WLR_RENDERER=gles2 WLR_BACKENDS=drm,libinput XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=labwc:wlroots GBM_BACKENDS_PATH=$HOME/l4t/gbm GBM_BACKEND=tegra LD_LIBRARY_PATH=$HOME/l4t/egl:$HOME/l4t/wsi:$HOME/l4t/lib ($limit)labwc ($flags) -C $HOME/l4t/labwc-empty -S \"($foot)\"; rc=$?; [ $rc = 124 ] && exit 0; exit $rc"
    open --raw scripts/run-in-seat-session.sh | ssh $root $"sh -s -- ($user) sh -c '($cmd)'"

# Shows an nvmap buffer on the screen through dma-buf export and Tegra DRM, in a
# logind session of its own like kmscube.
#
# Build the nvmap scanout test (static, nolibc) and run it on the device
[arg("host", long, help="Device and user to run as (default: $TEGRA_TEST_HOST or maia@192.168.0.163)")]
[arg("seconds", long, help="How long to show the buffer (default: 5)")]
nvhost-scanout host="" seconds="5":
    #!/usr/bin/env nu
    let host = if "{{ host }}" != "" { "{{ host }}" } else { $env.TEGRA_TEST_HOST? | default maia@192.168.0.163 }
    let user = $host | split row "@" | first
    let root = $env.TEGRA_HOST? | default $"root@($host | split row "@" | last)"
    make -s -C external/linux O=build-headers {{ kernel_common_flags }} headers
    # -fno-builtin: no printf() to puts() rewrite, nolibc has no puts();
    # Tegra 2 has no NEON
    (clang --target=armv7a-linux-gnueabihf -mcpu=cortex-a9 -mfpu=vfpv3-d16 -Os -static -nostdlib -fno-stack-protector -fno-builtin -fuse-ld=lld -Wall
        -I external/linux/tools/include/nolibc -I external/linux/build-headers/usr/include -include nolibc.h
        nvhost-compat/test/scanout_test.c -o nvhost-compat/test/scanout_test)
    rsync -a --mkpath -e "ssh -o IdentitiesOnly=yes -i scripts/maia_ed25519" nvhost-compat/test/scanout_test $"($host):l4t/"
    let card = ssh $root "ls /dev/dri/card* | head -n 1" | str trim
    open --raw scripts/run-in-seat-session.sh | ssh $root $"sh -s -- ($user) sh -c 'exec l4t/scanout_test ($card) {{ seconds }}'"

# List new patches on a lore list touching given paths (default: linux-tegra, drivers/soc/tegra/pmc.c)
[positional-arguments]
lore-scan *args:
    nu scripts/lore-scan.nu "$@"
