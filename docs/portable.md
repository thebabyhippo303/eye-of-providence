# Building a portable Linux trial

The ordinary build uses your distribution's libraries. To make a trial for older x86-64 systems, the optional portable configuration uses an Ubuntu 22.04 link sysroot and limits every installed executable and the shared library to glibc 2.35. It links the GCC C++ and compiler support runtimes statically. The normal native configuration remains available.

## Prepare the link inputs

Start with the [build prerequisites and source dependencies](../BUILD.md#prerequisites). This option also needs GCC, G++, binutils and the static GCC runtime development packages. The reference link used GCC 15.2 and binutils 2.46. Python versions without built-in Zstandard support also need the `zstd` executable.

```sh
python3 -IB tools/portable/make-sysroot.py .eop-build-jammy/sysroot-jammy
```

[make-sysroot.py](../tools/portable/make-sysroot.py) downloads eight Ubuntu packages pinned by version and SHA-512. They supply glibc, development linker scripts, libpng16, FreeType, zlib, libgcc, Brotli and bzip2. The tool verifies each package, extracts the library trees and keeps the packages in `.eop-build-jammy/sysroot-jammy.debs`. The output directory must be new. An existing package cache can be supplied with `--debs`. No container or system package installation is needed for this step.

## Create the trial

From the project root with the renderer dependencies already prepared, run the following commands.

```sh
export CC=clang-20 CXX=clang++-20
export EOP_PORTABLE_SYSROOT="$PWD/.eop-build-jammy/sysroot-jammy"
EOP_JOBS=2 sh tools/package-linux.sh build-portable dist
```

The packaging script builds a release, installs the runtime and development components into an isolated directory, checks the dependency paths, moves the installation and builds the example hosts against it. It writes the archive and its SHA-256 file under `dist/`.

For an existing native Ninja build you can reuse the compiled objects and change the final links. The following commands leave the source-built Dawn and dav1d installations alone.

```sh
cmake -S . -B build -DEOP_PORTABLE_SYSROOT="$PWD/.eop-build-jammy/sysroot-jammy"
EOP_JOBS=2 sh tools/package-linux.sh build dist
```

To switch that build directory back to native links, unset `EOP_PORTABLE_SYSROOT` in your shell and configure with `-DEOP_PORTABLE_SYSROOT= -DEOP_PORTABLE_NOTICE=`.

## Link behavior

[Portable.cmake](../cmake/Portable.cmake) selects the portable link for the distributed targets. [link.py](../tools/portable/link.py) places the sysroot libraries first, maps system PNG, zlib and FreeType references to their target equivalents, and checks the versioned symbols with `objdump`. It fails on a glibc requirement above 2.35 or a remaining versioned libstdc++ or C++ ABI requirement. The trial uses the destination machine's Vulkan implementation and GPU driver.

A [small compatibility object](../tools/portable/glibc_compat.c) supplies functions referenced by dependencies built with newer system headers. The C23 number and formatted-input entry points use the older runtime’s parsing rules. Applications depending on newer binary-number input syntax should use a native build. The compatibility object is compiled in GNU C11 mode. It stays out of the public ABI.

The build generates a notice for the statically linked runtimes from Debian or Ubuntu compiler-package metadata and the GCC Runtime Library Exception text. For a different packaging system, pass your matching notice through `EOP_PORTABLE_NOTICE` or `-DEOP_PORTABLE_NOTICE=/absolute/path/to/notice.txt`. Portable installs include this notice under `share/eye-of-providence/`. The sysroot itself is a build input and is excluded from the archive.

## Check a relocated archive

Verify the SHA-256, extract into a fresh directory and try `./run-trial.sh eye.png` there. The public [CMake example project](../BUILD.md#build-an-outside-host) also builds using only the installed package and normal host dependencies. Check the archive's `REQUIREMENTS.txt` on minimal systems. A compatible glibc alone does not establish whether the machine's driver supports its GPU.

For image comparisons, require an identical replay on the same hardware, driver, settings and build. Different drivers can round a channel to a neighboring byte value. The tests compare against the original reference within one level per RGB channel and require opaque alpha.
