# Eye of Providence - プロビデンスの目

**Trained on our games, zero lock-in to our games**

We measured draw states across Nimbus games and used them to specialize common GPU pipelines. New inputs use the general rendering path. Each host chooses what to cache.

Eye of Providence turns console graphics commands and video memory into pictures. It runs without a game ID, ROM, emulator, private installation or library of prerecorded shaders.

[Connect a host](HOSTS.md) · [Build the library](BUILD.md) · [Packet formats](docs/packets.md) · [Shader cache](docs/cache.md)

**[Linux x86-64 downloads](https://github.com/thebabyhippo303/eye-of-providence/releases)** · [Window controls and performance overlay](docs/gx-session.md#in-session-controls)

![Eye of Providence showing the Performance page in a GameCube window](docs/gx-menu.png)

| Starting input | What the SDK does | Example |
| --- | --- | --- |
| GameCube GX FIFO and RAM | Decode the command stream, draw offscreen and optionally return texture tiles or display rows | [FIFO window](examples/gx_fifo_host.c) and [typed window](examples/gx_session_host.c) |
| PS2 GIF paths | Assemble primitives and track GS uploads, render targets and texture sources across fields | [GIF host](examples/ps2_producer_host.c) |
| PSP GE lists | Follow control flow and read guest memory through host callbacks | [GE list host](examples/psp_producer_host.c) |
| GBA video memory | Collect changing scanlines into spans for the layer compositor | [Scanline host](examples/gba_producer_host.c) |

![An illuminated eye over a mountain lake, drawn from the included raster packet](docs/eye.png)

## Why Eye of Providence (v0.1)

This is **v0.1**. We operate from Linux, so Linux x86-64 is our build and distribution platform right now.

We built **24 native game ports** on this renderer inside The Nimbus Recompilation Project (TNRP), and have now decoupled it from our monolith and game-specific codebase into a standalone public C/C++ API serving **four consoles** (GameCube, PlayStation 2, PSP, and Game Boy Advance).

Right now, almost every recompilation project wastes time burning tokens to build a one-off renderer from scratch. Eye of Providence is meant to change that — though at v0.1, it is still in its infancy. Repeatable tooling and jigs are part of every engineer's Swiss army knife.

TNRP itself is primarily an experiment for our AI behavioral research and AEC prospects. We could keep sweeping games and titles one by one, but carrying an ever-growing catalog alone would be impossible to maintain. Now we are doing what we said we would and releasing parts of the toolset publicly — not yet as mature as we would like, so other projects can build directly with what we have made instead of starting from zero.

We will continue maintaining stewardship of the main TNRP launcher and its three standalone projects (TriBA, SABA, and KirBA). All official projects by us can be found on our website: [nimbusrecomp.org](https://nimbusrecomp.org).

## Render your first frame

With the Linux x86-64 trial unpacked, open a terminal in its directory and run this command on a hardware Vulkan device.

```sh
./run-trial.sh eye.png
```

Open `eye.png`. The image above came from this packet. The command uses the local GPU and the library in the unpacked directory. It prints a digest of the raw pixels. No compiler, window or game data is needed.

To change just the iris, generate a second packet and render it. Replay the original to compare the two results.

```sh
./bin/eop_scene amber.ngsf --amber
./bin/eop_replay ps2 amber.ngsf amber.png
./bin/eop_replay ps2 share/eye-of-providence/eye.ngsf original.png
```

To see all four scenes and their edits side by side, run the following command in the unpacked trial. Open `my-gallery/index.html` in a browser to drag the comparison divider. The viewer and all eight images stay on your machine.

```sh
./render-gallery.sh my-gallery
```

The source checkout has a separate [build path](BUILD.md#from-a-clean-checkout). Its first build compiles Dawn, dav1d and the renderer. Budget tens of minutes for that step. Once the dependencies are ready, `cmake --build build --target eop_first_frame --parallel 2` renders `build/eye.png`.

## Draw a GameCube command stream

![An observatory suspended above a bank of clouds, drawn by the GX path](docs/observatory.png)

```sh
./bin/eop_replay gc share/eye-of-providence/observatory.ngxf observatory.png
./bin/eop_scene_gc eclipse.ngxf --eclipse
./bin/eop_replay gc eclipse.ngxf eclipse.png
```

The [scene generator](examples/scene_gc.cpp) creates the observatory from vertex colors and coordinates. The offscreen GX path also accepts indexed geometry, RAM-backed lists, textures, palette data, depth, blending and copy commands. The [packet guide](docs/packets.md#gamecube-graphics-stream) describes ordering and limits. The [window guide](docs/gx-session.md) covers live typed draws and raw FIFO playback.

## Try the handheld examples

![A colored crystal above a city and a receding grid, drawn from a handheld packet](docs/prism.png)

```sh
./bin/eop_replay psp share/eye-of-providence/prism.ngef prism.png
./bin/eop_scene_psp solar.ngef --solar
./bin/eop_replay psp solar.ngef solar.png
```

The [raster example](examples/scene.cpp) writes a PS2 NGSF v3 packet. The [portable example](examples/scene_psp.cpp) writes a PSP NGEF v1 packet. Both create their geometry from scratch. The [C replay program](examples/replay.c) supplies the bytes to the public API, waits for the GPU, reads RGBA pixels and writes a PNG.

The [GBA example](examples/scene_gba.cpp) combines tile layers and a sprite. Change the sky palette with `--dawn`.

![A floating eye over a brick pyramid and a tiled night sky](docs/tiles.png)

```sh
./bin/eop_replay gba share/eye-of-providence/eye.nagb tiles.png
./bin/eop_scene_gba morning.nagb --dawn
./bin/eop_replay gba morning.nagb morning.png 2
```

## Run the producers

Each client builds its input from scratch, submits it through the installed C API and checks the result. The PS2 client uploads a texture, reuses it on a second field and replaces it on a third. The PSP client stalls and resumes a list. The GBA client changes video state while the display is being scanned.

```sh
./bin/eop_ps2_producer_host --write-ngsf first.ngsf
./bin/eop_psp_producer_host --write-ngef peak.ngef
./bin/eop_gba_producer_host --write-nagb coast.nagb
```

Use `eop_replay` with the corresponding console name to view those packets. The [host guide](HOSTS.md) shows the commands and explains which data persists between frames.

## Use it from a host

The offscreen C ABI starts in [eop.h](include/providence/eop.h). API version 3 adds producers and GameCube copy readback. Set `CMAKE_PREFIX_PATH` to the unpacked directory or install prefix, then link against the provided CMake target.

```cmake
find_package(EyeOfProvidence CONFIG REQUIRED)
target_link_libraries(my_host PRIVATE EyeOfProvidence::Renderer)
```

Call `eop_open` with a console and scale, submit one frame with `eop_submit`, and query and read the picture with `eop_read_rgba8`. Call `eop_close` when finished. The [packet guide](docs/packets.md) covers the format, ownership, errors and readback. The [installed examples](BUILD.md#build-an-outside-host) are a standalone CMake project.

**Shader storage is up to the host.** Use `eop_open` for no application cache. Use `eop_open_cached` to collect local backend data, replay from an existing store, or do both. The [cache example](examples/cache.cpp) gives each game an independent store. See [per-game collection](docs/cache.md).

## Scope and origin

One shared library contains the GameCube GX, Game Boy Advance layer compositor, PSP Graphics Engine and PS2 Graphics Synthesizer paths. The source comes from Nimbus Alpha 2.4. Existing host entry points and optional game-specific optimizations remain for compatibility. The original launcher, CPU recompiler, commercial games, packs and captures are outside this release.

[Source history and differences](PROVENANCE.md) · [Build and test](BUILD.md) · [Dependency sources](DEPENDENCIES.md)

## License

[GPL-3.0-only](LICENSE) applies to the Nimbus contributions. Upstream code and fonts retain their respective licenses. See [licensing and scope](LICENSING.md) and the [third-party notices](THIRD_PARTY_NOTICES.txt).
