# Dependency sources

[tools/bootstrap.py](tools/bootstrap.py) obtains 17 public inputs identified by [dependencies.lock.json](dependencies.lock.json). It verifies source archives, the OpenGL registry file and four local patches, applies the patches to fresh sources, and checks the resulting files. It builds Dawn and dav1d locally. CMake consumes the other pinned source trees with FetchContent downloads disabled.

## What the bootstrap builds

| Component | Source and treatment |
|---|---|
| Dawn and Tint | [encounter/dawn at 266c1cf](https://github.com/encounter/dawn/tree/266c1cf8de969a364afa4fa49311631fc99a881e). The Linux build produces a static WebGPU library with Vulkan, desktop OpenGL and GLES. |
| Dawn dependencies | SPIRV-Headers, SPIRV-Tools, Vulkan-Headers, Vulkan-Utility-Libraries, EGL-Registry, the OpenGL XML registry, webgpu-headers and Chromium’s Abseil revision. The lock specifies the revision and destination of each input. |
| dav1d | [VideoLAN 1.5.1](https://download.videolan.org/pub/videolan/dav1d/1.5.1/), built with Meson and NASM as a position-independent static library for AV1 playback. |
| SDL | [3.4.10](https://github.com/libsdl-org/SDL/tree/release-3.4.10) with the included Android surface synchronization patch. The Linux build uses SDL’s BSD option for HIDAPI. |
| Other renderer sources | Abseil 20240722.0, fmt 12.1.0, ImGui 1.91.9b docking, SQLite 3.51.3, Tracy 6789e7d and xxHash 0.8.3. |

The host supplies zlib, libpng, FreeType and Zstandard. The Linux build uses the FreeType Project License option and the Zstandard BSD option. The [notices](THIRD_PARTY_NOTICES.txt) also preserve credits for components and configurations used by Nimbus. Installed system library versions may differ.

## Patched Dawn

The patch order is [EGL swap interval](patches/dawn/nimbus1-linux-x86_64.patch), [dynamic render state](patches/dawn/nimbus2.patch), then [blend state fixes](patches/dawn/nimbus2-fix5.patch). The renderer calls the added entry points. A stock Dawn binary lacks them. The bootstrap verifies the 28 resulting files and supplies an archive version derived from the lock to Dawn’s cache key generator. It builds the package in the layout expected by Aurora. The directory name `dawn-prebuilt-v20260618.032059-nimbus2-linux-x86_64` is retained for compatibility.

The SDL patch is applied exactly once to stock source. See the [Dawn license](patches/dawn/LICENSE) and [SDL license](patches/SDL-LICENSE.txt) for upstream material in the patches.

## What is verified

- Fixed downloads are checked by byte length and SHA-256. Gitiles regenerates tar metadata for Chromium’s Abseil. That input is verified by the SHA-256 of sorted records containing each file’s lowercase SHA-256, two spaces, its relative path and a newline.
- The seven source trees consumed by CMake have independent file counts and tree hashes. Each tree digest covers sorted relative names, a zero byte after each name, and each file’s binary SHA-256.
- Dawn and dav1d are compiled locally. The receipt records those installed trees and the source lock hash. `--verify` detects local changes against the receipt and the pinned source trees. It records a local build. Binary output can vary by compiler and system.

See [BUILD.md](BUILD.md) for the normal, offline and alternate-prefix commands.
