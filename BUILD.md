# Build and run

## Linux trial

Use an x86-64 Linux system with a hardware Vulkan adapter, the Vulkan loader, working graphics drivers and the shared libraries listed in the trial’s `REQUIREMENTS.txt`. The runtime uses libpng 1.6, FreeType and their dependencies. On Ubuntu 22.04 and Debian 12 the corresponding package names include `libpng16-16`, `libfreetype6` and `libvulkan1`. Newer releases may use different package names. A headless session works when the GPU is accessible.

A minimal Linux session also needs a private writable `XDG_RUNTIME_DIR` for drivers that require it. On headless systems give the process access to the render node. The offscreen tools work without X11 or Wayland. The two GX window clients need a display.

From the unpacked directory, run `./run-trial.sh eye.png`. The trial includes the patched backend in the shared library. The rest of this guide covers building the source and using the library in another project.

## Prerequisites

The standalone build targets Linux x86-64. Use a C++20 toolchain, CMake 3.25 or newer, Ninja, Python 3.12 or newer with Jinja2, Git, Meson, NASM, pkg-config and Bash. Some tests use g++. The reference build used Ubuntu 26.04, Clang 20, CMake 4.2, Python 3.14 and Meson 1.10.

On Ubuntu with these versions available, install the development packages with the following command.

```sh
sudo apt-get install build-essential git cmake ninja-build pkg-config clang-20 lld-20 \
  python3 python3-jinja2 meson nasm libx11-dev libx11-xcb-dev libxcb1-dev \
  libxext-dev libxrandr-dev libxfixes-dev libxcursor-dev libxi-dev libxss-dev \
  libxkbcommon-dev libwayland-dev wayland-protocols libgl-dev libegl-dev \
  libpng-dev zlib1g-dev libfreetype-dev libzstd-dev
```

## From a clean checkout

Run from the repository root. Downloading sources, compiling dependencies and building the library are separate steps. With the sources cached, a reference Linux build spent about 19 minutes building the dependencies with three jobs and another seven minutes building the renderer and its tools with two jobs. Timings depend on hardware, load and compiler settings.

```sh
export CC=clang-20 CXX=clang++-20
python3 -IB tools/bootstrap.py --jobs 2
python3 -IB tools/bootstrap.py --verify
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --timeout 240
```

A GPU, display, game directory, game ID and precompiled records are unnecessary for these commands. The default build retains the compiler's hardening settings. The historical performance option `-DNIMBUS_HARDENING=OFF` disables supported stack, control-flow and fortification protections. Leave hardening on for ordinary builds.

On a machine with hardware Vulkan, draw the included traces.

```sh
./build/eop_replay ps2 examples/eye.ngsf build/eye.png
./build/eop_replay psp examples/prism.ngef build/prism.png
./build/eop_replay gc examples/observatory.ngxf build/observatory.png
./build/eop_replay gba examples/eye.nagb build/tiles.png
./build/eop_cache ps2 examples/eye.ngsf
```

Use `cmake --build build --target sagas_live_graphics --parallel 2` for the shared library alone. The Linux output is `build/renderer/base/native/sagas/libsagas_live_graphics.so`. It keeps the existing SONAME so Nimbus hosts can use it too. The CMake target for new hosts is `EyeOfProvidence::Renderer`.

## Build an outside host

The [host guide](HOSTS.md) maps each console's input to the example that consumes it. API v3 includes the offscreen functions, GX session and copy headers, the GE validator and the PS2, PSP and GBA producers. The installed example project has no source-tree dependency.

The unpacked trial is already an installation prefix. For a source build, install the library, headers, CMake configuration and examples into a new directory.

```sh
prefix="$PWD/install"
cmake --install build --prefix "$prefix" --component Runtime
cmake --install build --prefix "$prefix" --component Development
```

For the trial, set `prefix` to the absolute path of the unpacked directory instead. The example host below finds the installed library through CMake. The replay program links libpng for writing its output. No path to the renderer's source or to Dawn is required.

```sh
cmake -S "$prefix/share/eye-of-providence/examples" -B outside-build \
  -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_BUILD_TYPE=Release
cmake --build outside-build --parallel 2
./outside-build/eop_scene changed.ngsf --amber
./outside-build/eop_replay ps2 changed.ngsf changed.png
```

The three producer examples can be checked by running `eop_ps2_producer_host`, `eop_psp_producer_host` and `eop_gba_producer_host` from `outside-build`. Each accepts `--scale 1` or `--scale 2`. The default build also provides `eop_gx_session_host` and `eop_gx_fifo_host` for interactive testing.

The default GameCube window accepts both typed commands and raw FIFO writes. `-DNIMBUS_GX_NO_FIFO=ON` omits the raw window decoder and its example. `-DEOP_GX_COMPUTE_TEXTURES=ON` selects GPU texture decoding for the default offscreen GameCube context. A host can select its own options with `eop_gc_open` regardless of that default.

## Offline and resumable builds

The bootstrap caches about 73 MiB in `.eop-cache/`. To transfer a cache, run the first command on a connected machine. Copy the cache and source checkout to the build machine, then run the remaining commands with the prerequisites installed.

```sh
python3 -IB tools/bootstrap.py --download-only --cache .eop-cache
export CC=clang-20 CXX=clang++-20
python3 -IB tools/bootstrap.py --offline --cache .eop-cache --work-dir .eop-build-source --jobs 2
python3 -IB tools/bootstrap.py --verify
```

`--work-dir` retains intermediate sources and objects. Repeat the same command to resume after an interrupted compile. Use an empty folder on the installation filesystem. Keep the cache, workspace and installation separate. Without `--work-dir` the intermediate directory is temporary.

For a separate installation, add `--prefix /path/to/deps` and pass `-DEOP_DEPENDENCIES=/path/to/deps` when configuring CMake. Use `python3 -IB tools/bootstrap.py --prefix /path/to/deps --verify` to check the local receipt. CMake can use a compatible existing installation containing `renderer/` and `dav1d/` directly.

For a damaged download choose a fresh `--cache`. For a changed source lock use a new prefix, workspace and CMake build directory. Investigate any checksum mismatch before changing a pin. The [dependency guide](DEPENDENCIES.md) identifies the sources and patches.

## Windows x64

The Windows renderer is cross-built on Linux with [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw) and packed as `eye-of-providence-VERSION-windows-x86_64.zip`:

```sh
python3 -IB tools/bootstrap.py
EOP_JOBS=8 sh tools/build-windows.sh path/to/dawn-nimbus2-windows-amd64 build-windows dist
```

The script downloads and checks the pinned LLVM-MinGW release and the renderer's Windows-only dependencies (zlib-ng, libpng, FreeType, zstd: on Linux the system provides them), builds dav1d for Windows from the pinned source with Meson, configures with `platform/windows/llvm-mingw-x86_64.cmake`, builds `libsagas_live_graphics.dll` and packs it with every DLL it loads that is not part of Windows. It stops if a DLL in the package needs one that is neither in the package nor part of Windows. It needs `curl`, `tar`, `zip`, `cmake`, `ninja`, `meson` and `nasm`.

Dawn for Windows is built with MSVC by the Dawn fork's own release recipe from the same patched source the Linux bootstrap builds (`dependencies.lock.json`, `patches/`). Each Windows release carries that install tree as `dawn-nimbus2-windows-amd64.zip`; unpack it and give its folder to the script. The renderer uses Vulkan on Windows, as on Linux.

## Android arm64

The Android renderer is built on Linux with the Android NDK and packed as `eye-of-providence-VERSION-android-arm64.zip`:

```sh
python3 -IB tools/bootstrap.py
EOP_JOBS=8 sh tools/build-android.sh path/to/dawn-nimbus2-android-aarch64 build-android dist
```

The script downloads and checks the pinned NDK r29 (or uses `ANDROID_NDK`) and the renderer's dependencies the NDK does not provide (libpng, FreeType, zstd: zlib comes with the NDK), builds dav1d for Android from the pinned source with Meson, configures for arm64-v8a and Android 11 (API 30) with the NDK's toolchain file and pkg-config switched off, and builds the renderer with SDL3 as a shared library. The package holds `lib/arm64-v8a/` (the renderer, `libSDL3.so` and the NDK's `libc++_shared.so`) and `java/`, SDL's Java side for that `libSDL3.so`, which an app compiles in. The script stops if a library in the package needs one that is neither in the package nor part of Android. It needs `curl`, `tar`, `unzip`, `zip`, `cmake`, `ninja` and `meson`.

Dawn for Android is built by `tools/build-dawn-android.py` from exactly the source the Linux bootstrap builds: the bootstrap prepares it (the archives of `dependencies.lock.json`, checked, with the patches of `patches/dawn/`), and the tool configures it as the Dawn fork's release recipe configures Android, builds it with NDK r29 and checks that the tree names no path of the machine that built it:

```sh
python3 -IB tools/build-dawn-android.py dawn-nimbus2-android-aarch64 --ndk path/to/android-ndk-r29 --jobs 8
```

Each Android release also carries that install tree as `dawn-nimbus2-android-aarch64.zip`; unpack it and give its folder to `tools/build-android.sh`. The renderer uses Vulkan on Android.

## Tests and packaging

Default CTest covers console dispatch with empty and unknown IDs, command decoding, shaders, input, UI and asset mapping. To include hardware checks, run the following commands.

```sh
cmake -S . -B build -DEOP_TEST_GPU=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --timeout 240
```

The additional tests exercise synthetic frames, device readback, packet refusal and pipeline creation. Some negative tests intentionally terminate a child that tries to create a pipeline after a lock. The parent checks that outcome.

With a graphical session available, add `-DEOP_TEST_GX_WINDOWS=ON` to the GPU configuration. The optional `gx-window` tests open a Vulkan window at 1× and 2× internal resolution with both single-sample and 4× multisample targets. They read the renderer's own color buffer from a temporary directory. They never capture the desktop. The tests verify all twelve frame digests arrive at shutdown and check every displayed RGB pixel for all 16 logic operations, overlapping triangles, alternate rows and a RAM texture that shares an address with the previous display copy. It requires the default diagnostic hooks (`NIMBUS_FINAL_RELEASE=OFF`).

~~~sh
cmake -S . -B build -DEOP_TEST_GPU=ON -DEOP_TEST_GX_WINDOWS=ON
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure -L gx-window
~~~

`EOP_JOBS=2 sh tools/package-linux.sh build-package dist` builds and packs a native Linux trial. `sh tools/package-linux.sh --installed "$prefix" dist` checks and packages a completed installation. Read `REQUIREMENTS.txt` before moving a native build to an older distribution. For the optional glibc 2.35 link, see [the portable build guide](docs/portable.md).

The renderer supports [per-game cache callbacks](docs/cache.md) with no registration requirement. `EOP_NIMBUS_PROFILES` defaults to `OFF`. Legacy host integrators can opt into the optional Nimbus first-start registry. The public examples use the offscreen API independently of that registry.
