# Producing a frame

A host opens one offscreen context per graphics stream. No game identifier, BIOS, capture from a commercial game, or external shader collection is required. The examples here use the native resolution. Set the scale argument to an integer from 1 through 8 to increase it.

## The C interface

[providence/eop.h](../include/providence/eop.h) is the entry point. The [replay client](../examples/replay.c) is a complete C example, including file I/O, size checks, error handling and PNG output. A minimal call sequence for an existing byte buffer looks like this.

```c
#include <providence/eop.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int draw(const void *packet, size_t count) {
    if (eop_api_version() < EOP_API_VERSION) return 0;
    EopContext *ctx = eop_open("ps2", 1);
    unsigned width = 0, height = 0;
    unsigned char *rgba = NULL;
    int ok = ctx && eop_submit(ctx, packet, count) && eop_wait(ctx, 10000)
             && eop_read_rgba8(ctx, NULL, 0, &width, &height);
    if (ok && width && height && width <= SIZE_MAX / 4 / height) {
        size_t bytes = (size_t)width * height * 4;
        rgba = malloc(bytes);
        ok = rgba && eop_read_rgba8(ctx, rgba, bytes, &width, &height);
        /* Consume the pixels here when ok is 1. */
    } else {
        ok = 0;
    }
    if (!ok) fprintf(stderr, "Drawing failed. %s\n", eop_last_error());
    free(rgba);
    eop_close(ctx);
    return ok;
}
```

- Submit one complete packet per call. The input buffer belongs to the caller. It can be reused or freed as soon as `eop_submit` returns. Keep the same context for frames that depend on prior textures or targets.
- `eop_wait` uses milliseconds. `eop_read_rgba8` also waits. A null destination or zero capacity queries the displayed width and height. A short buffer is refused with the required dimensions. Before the first displayed frame, the query fails and returns zero dimensions.
- Pixels are tightly packed, top row first, with one byte each for red, green, blue and alpha. The displayed image is opaque. Non-presenting frames can leave the previous picture in place.
- For a failed operation, read or copy the thread-local `eop_last_error()` before calling anything else, including `eop_close`. Most calls use zero or a null pointer for failure. `eop_gc_copy_count` returns −1 on error. A PSP list can also stall, yield or pause. Use one thread at a time per handle.
- Treat local frame files and cached driver data as trusted inputs. The examples check sizes and reject truncated packets. They are intended for development with your own data.

## PS2 graphics stream

For GIF input, start with the [PS2 producer](../include/providence/ps2_producer.h) and the [three-field client](../examples/ps2_producer_host.c). Supply little-endian GIF bytes from paths 1, 2 and 3 after path arbitration. CPU emulation, DMA chain traversal, VIF and VU execution remain host responsibilities. The renderer accepts the NGSF packet returned by the producer. Keep the producer and renderer paired while upload IDs are live.

The NGSF v3 header supports two layouts. In the live collector layout, `blob_offset` is 64 and records follow the blob at its next 16-byte boundary. In the sample below, records start at 64 and the vertex blob comes after them. Use `ngs_record_offset` to locate the first record. Uploads must precede uses. A draw or target write naming a missing or freed upload makes offscreen submission fail before any upload in that packet can take effect.

Use `eop_open("ps2", scale)`. The [wire declarations](../include/providence/raster_frame.h) define NGSF v3 and the [scene generator](../examples/scene.cpp) writes [eye.ngsf](../examples/eye.ngsf). The sample consists of one little-endian frame with four records and one vertex array.

| Part | Offset | Contents |
|---|---:|---|
| Frame header | 0 | 64 bytes. Magic `NGSF`, version 3, total length, record counts and blob range. |
| State | 64 | 8-byte record header and 256 bytes of registers. Full-frame scissor, color clamping, depth test always passes. |
| Target | 328 | 8-byte record header and 32 bytes describing color and depth storage. |
| Draw | 368 | 8-byte record header and 32 bytes describing a triangle list and its vertex span. |
| Display | 408 | 8-byte record header and 64 bytes selecting the 640 × 360 picture. |
| Blob | 480 | 2,018 triangles, three 88-byte vertices each, with 16-byte blob alignment. |

In NGSF, `NimbusGsRecord.bytes` includes the eight-byte record header. The vertex offset is relative to the start of the blob. The generator packs RGBA into a little-endian 32-bit word and supplies positions in target pixels. It uses the generic stencil keep policy with no title-specific flags. Rebuild the packet with `eop_scene amber.ngsf --amber` to change the iris. At 1×, pixel (299, 160) changes from (34, 142, 143) to (222, 93, 44) on the reference render.

## PSP graphics stream

For raw GE display lists, use [psp_producer.h](../include/providence/psp_producer.h). The [C example](../examples/psp_producer_host.c) resolves guest addresses, runs a subroutine, resumes at a stall and consumes the FINISH event. A host can execute several lists before it supplies the display registers and seals the field. The producer validates the packet before returning it. `nimbus_ge_frame_validate` is also available for packets supplied by a different producer.

Use `eop_open("psp", scale)`. The [portable frame declarations](../include/providence/portable_frame.h) describe NGEF v1. [scene_psp.cpp](../examples/scene_psp.cpp) produces [prism.ngef](../examples/prism.ngef) without a decoder or PSP memory image.

The sample starts with a 64-byte header, followed by state, target, draw and display records. Each `NimbusGeRecord.bytes` counts its payload only. The payloads are 1,664, 32, 64 and 24 bytes. Each record has an additional eight-byte header. The record region ends at byte 1,880. Eight bytes of padding place the vertex array at byte 1,888. Offsets in a GE draw are absolute offsets from the start of the frame.

The sample uses screen-space coordinates, per-vertex color, a 512-pixel storage stride and a 480 × 272 display. Each vertex is a 32-bit packed RGBA color followed by three 32-bit floats. Run `eop_scene_psp solar.ngef --solar` to change the crystal. On the reference render the centerline pixel (240, 80) changes from (89, 239, 241) to (255, 186, 99).

## GameCube graphics stream

Use `eop_open("gc", scale)` or [select GX options per context](../HOSTS.md#gamecube). [gx_frame.h](../include/providence/gx_frame.h) defines the 32-byte NGXF v1 header. The eight-byte magic is `NGXFRM01`. Append six little-endian 32-bit fields in this order.

| Offset | Meaning |
| --- | --- |
| 8 | Version 1 |
| 12 | FIFO length in bytes, from 1 byte to 64 MiB |
| 16 | Physical base of the RAM range, zero if absent |
| 20 | RAM length in bytes, up to 24 MiB |
| 24 and 28 | Reserved, both zero |

The FIFO follows the header without padding. Append exactly the declared RAM bytes after the FIFO. The base must be a physical address and the end of the range must be at most 0x20000000. Preserve big-endian console order for FIFO words, floats, vertex counts, palette values and guest arrays.

The [observatory producer](../examples/scene_gc.cpp) writes a [640 × 480 scene](../examples/observatory.ngxf). It sets up the projection and viewport, supplies direct XYZ floats and RGBA8 colors in one triangle list, selects raster color in the combiner and requests a display copy. The front end decodes the commands, the GX planner builds draw plans, and the offscreen context uses the generated draw shaders and its own GPU targets. The `--eclipse` edit changes the sun. At 1× the reference pixel (303, 151) changes from (255, 233, 144) to (14, 21, 49).

The decoder supports direct and indexed inputs, indexed XF loads, non-nested display lists, texture arrays, palette loads, mipmaps, indirect coordinates, depth tests and writes, culling, blend factors, write masks and logic operations. Display-list addresses and lengths must be multiples of 32 bytes. The packet must end with exactly one display copy. Submit a self-contained command sequence each time. Keep referenced arrays and texture levels in range, including any mip level reachable by the sampler.

The renderer samples single-level nearest textures at the chosen texel center. This avoids selecting a neighboring texel when a texture width such as 100 cannot represent every normalized edge exactly. For scaled texture copies, the sampler uses the actual GPU dimensions and retains fractional positions within a guest texel. Wrap and mirror addressing still belong to the texture unit. Linear and mipmapped lookups retain their filter coordinates.

For regular two-component texture coordinates, interpolation at an integer edge can return a value just below it. The shader allows two single-precision units of relative roundoff, capped at 1/4096 of a texel, before nearest sampling and indirect coordinate truncation. Only contributing vertices with clip W equal to one and ST endpoints on the 1/128 normalized grid qualify. Projective coordinates, post transforms and explicit offsets off that grid bypass the correction. Linear filtering can still vary across GPU drivers.

Unlit vertex colors interpolate in byte units. Values within 1/65536 of a byte step of a half-integer use the nearest even byte. On sloping gradients, one level of variation between GPU implementations remains possible. The five- and six-bit color formats select their nearest eight-bit storage value explicitly. An unfiltered display copy with vertical scaling uses a rational linear interpolation between source row centers. At an exact tie it selects the even byte.

A field mask controls even and odd scanline writes to the EFB, including depth. It follows the native line number at higher scales. The display copy independently selects all, even or odd lines.

Set BP register 0x4B before a texture copy. The destination can be outside the packet's input RAM. A later texture binding at that address reads the GPU copy. Reusing the address replaces that texture for subsequent draws. The renderer leaves the input buffer unchanged. An earlier read at the address still needs its original bytes in the packet, as do vertex arrays, palettes and display lists. A copy with the clear flag applies the clear even when the destination has no backing in guest RAM.

For use in a later packet or by the CPU, enable [copy capture](../include/providence/gx_copy.h) before submission, then write the captured rows into guest RAM as shown in the [copy example](../HOSTS.md#carry-a-copy-into-guest-memory). Capture is opt-in. The host can request tiled texture rows, YUYV display rows or both. Rows come back in command order at console dimensions.

The [window client](gx-session.md) and offscreen renderer share the GX planner. The offscreen route has independent render targets and per-context options. A matrix palette used by an internal batching path is separate from the XF matrix and palette data a host sends through the FIFO.

## GBA tile and sprite stream

For changing video memory use [gba_producer.h](../include/providence/gba_producer.h). The [scanline example](../examples/gba_producer_host.c) feeds 160 lines, reloads an affine reference in mid-frame and changes VRAM again later. A host can supply raw arrays or page versions. When using versions, account for every CPU, DMA and restore write.

Use `eop_open("gba", scale)` with [agb_frame.h](../include/providence/agb_frame.h). A [small CPU producer](../examples/scene_gba.cpp) constructs [eye.nagb](../examples/eye.nagb) from tile maps, palettes and an object. The compositor draws the background layers and sprite in hardware priority order. No image buffer or pointer is serialized.

The first eight bytes are the ASCII string `NAGBFRM1`, followed by the little-endian 32-bit version 1 and a 32-bit span count from 1 to 160. Each span starts with a 16-bit first line, 16-bit line count, zero 32-bit reserved word, and 64-bit machine tick. It then stores 98,304 bytes of VRAM, 1,024 bytes of palette RAM, 1,024 bytes of object attribute memory and 96 bytes of display registers. The span occupies 100,464 bytes. A single-span frame takes 100,480 bytes including its header.

Spans cover lines 0 through 159 in order, with no gaps, overlaps or trailing bytes. For a register or palette change halfway down the screen, use spans (0, 80) and (80, 80), each with its own memory snapshot. The sample produces 240 × 160 pixels at 1× and 480 × 320 at 2×. The `--dawn` edit changes the sky while preserving the pyramid and eye. See [the span test](../tests/eop_gba_scene.cpp) for priority and scaling checks.

See the [host guide](../HOSTS.md#scope-of-this-interface) for current limits and caller responsibilities.

## Replaying and comparing

The first argument of `eop_replay` is the console, followed by a single packet, an output PNG and an optional scale. It prints the FNV-1a digest over the raw RGBA bytes. Compare raw pixels or their digests when testing changes. PNG encoder versions may produce different file bytes for the same image. Driver precision can also affect individual pixels. The bundled fixtures are the reference inputs.

Two additional tools are available in a source build. `gecore_replay` decodes a PSP `.gecap` capture before rendering. `gscore_perf` reads a series of NGSF packets and can write per-frame digests and PNGs. For example, after building the tools, use the commands below for captured data you supply.

```sh
mkdir -p build/replay-gs
./build/renderer/base/graphics/gscore/gscore_perf trace.ngsf --png build/replay-gs --png-every 1 --digests build/replay-gs/digests.txt
./build/renderer/base/graphics/gecore/gecore_replay trace.gecap --out build/replay-ge --scale 1
```

Single-frame files are the simplest way to try a change in another host.
