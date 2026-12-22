# Connect a graphics producer

The C API has two stages. A producer converts graphics commands or changing video memory into a packet. The renderer consumes that packet and returns a picture. A host that already builds the packet can skip the producer.

| Input the host has | Start here | Pass to `eop_submit` | Working C example |
| --- | --- | --- | --- |
| GameCube GX FIFO and referenced RAM | `providence/gx_frame.h` | NGXF v1 | [Replay a FIFO in a window](examples/gx_fifo_host.c) |
| PS2 GIF paths and display registers | `providence/ps2_producer.h` | NGSF v3 | [Upload, reuse and replace](examples/ps2_producer_host.c) |
| PSP GE lists and guest memory callbacks | `providence/psp_producer.h` | NGEF v1 | [Call, stall and resume](examples/psp_producer_host.c) |
| GBA VRAM, palette, OAM and video registers at each scanline | `providence/gba_producer.h` | NAGB v1 | [Three video spans](examples/gba_producer_host.c) |

The GameCube renderer also has a live [typed command client](examples/gx_session_host.c) that presents directly to a window.

## Overlap frame rendering with host work

[frame_queue.h](include/providence/frame_queue.h) is an optional, header-only POSIX adapter for C and C++ hosts using the offscreen API. Link the host with `-pthread`. The public library stays at API version 3. The queue can hold one immutable packet, which lets the host prepare the next frame while the worker submits and reads the current one.

Initialize an `EopFrameQueue` at a stable address with `eop_queue_init(&queue, 1)`. Check its return value if you need to distinguish the worker from the synchronous fallback. Use `0` for the second argument to request synchronous mode. Both modes accept the same operations.

1. Send the packet using `eop_queue_send(&queue, ctx, data, size, field, visible)`. Pass zero for `visible` when a picture is optional during startup. A busy queue refuses a second send.
2. Keep the packet and context alive. Leave the packet unchanged and give the worker exclusive use of the context. Poll `eop_queue_receive(&queue, 0)` or wait with `eop_queue_receive(&queue, 1)`. A null result means no completed packet is available. An error is in the returned result's `error` array, since the renderer's last error is thread-local.
3. Release the input packet after receipt. For an accepted result with `valid` set, use `width`, `height` and `pixels` before the next send, or call `eop_queue_swap_pixels` to keep the picture for display. The swap exchanges a caller-owned allocation for the completed one. Begin with a null pointer and zero capacity. Free the final front buffer yourself.
4. Call `eop_queue_destroy` before closing the context. This waits for pending work and releases queue-owned storage. The input packet always remains the host's responsibility.

[The public host test](tests/public_host.cpp) compares both modes to direct rendering on all four consoles. It checks refusal, the previous picture after an error and shutdown with an outstanding frame.

## Try the installed clients

Run these commands from the root of the unpacked Linux package. The first three producers verify pixels and write one reusable example packet each. Replay writes a PNG from each packet. The included GameCube packet is ready to render.

```sh
./bin/eop_ps2_producer_host --write-ngsf upload.ngsf
./bin/eop_psp_producer_host --dusk --write-ngef dusk.ngef
./bin/eop_gba_producer_host --write-nagb coast.nagb
./bin/eop_replay ps2 upload.ngsf upload.png
./bin/eop_replay psp dusk.ngef dusk.png
./bin/eop_replay gba coast.nagb coast.png
./bin/eop_replay gc share/eye-of-providence/observatory.ngxf observatory.png
```

The following two examples need a display. Each keeps its settings and device cache in a separate output directory.

```sh
mkdir -p typed-window fifo-window
./bin/eop_gx_session_host typed-window
./bin/eop_gx_fifo_host share/eye-of-providence/observatory.ngxf fifo-window
```

Rebuild the clients as an outside developer using only the installed headers and library, CMake, a C/C++ toolchain and libpng.

```sh
cmake -S share/eye-of-providence/examples -B outside-build -DCMAKE_PREFIX_PATH="$PWD"
cmake --build outside-build --parallel 2
./outside-build/eop_ps2_producer_host --scale 2
```

## Keep state with the stream

1. Include `providence/eop.h`. Check `eop_api_version() >= EOP_API_VERSION`. The producer interfaces and GameCube copy capture require API version 3.
2. Open one renderer per stream with `eop_open` or `eop_open_cached`. The latter accepts a host-owned cache. A producer can run without a GPU until the host requests a GPU-owned region or submits a packet.
3. Feed data in execution order. Finish the packet and submit the bytes before the producer reuses their storage. The renderer takes its own copy before returning. Keep successive dependent frames on the same context.
4. Call `eop_read_rgba8` with a null destination and zero capacity to query the dimensions. Check the size calculation, allocate four bytes per pixel and call again. The first row is the top row. A read waits for GPU work.
5. On failure, copy `eop_last_error()` immediately. Producer-specific error functions retain the last message for that handle. A decoder error can leave a partially executed list or field. Reset the producer and rebuild its inputs from a known point. If a stream loses resident data, restart the renderer and replay from an upload-complete field.
6. Close the producer and renderer after the last field. Use one caller at a time per handle. Independent offscreen contexts can run on different threads. Window sessions use process-wide display resources. Close the previous session before opening another one in the same process.

## PS2

Provide the field's PCRTC display registers to `eop_ps2_producer_begin`. Give `eop_ps2_producer_feed` the GIF bytes for path 1, 2 or 3 in the order they reached the GS. Each path retains its tag and any partial quadword. The producer decodes PACKED, REGLIST and IMAGE payloads, assembles GS primitives, tracks upload and target ownership, and resolves texture sources. `eop_ps2_producer_finish` returns the NGSF packet. An incomplete tag can be completed by supplying the missing bytes and calling finish again.

A host can attach the corresponding PS2 renderer with `eop_ps2_producer_attach` before the first field. A transfer from a renderer-owned color surface then submits the preceding work as a hidden packet, waits for the requested region, and continues the same field. No synthetic display is inserted. Read the latest local-to-host transfer with `eop_ps2_producer_readback`. A null destination queries the byte count. Upload-backed transfers can be served without a renderer. Closing the attached renderer invalidates the link.

The example issues a texture upload once, draws it in a different location on the next field without another upload, then replaces it at the same GS address. It writes only the first packet to disk. Later packets can refer to uploads retained by the renderer.

## PSP

The producer copies an `EopPspMemory` callback table. The host owns the mapped guest memory. Addresses are 28-bit byte addresses. A callback must transfer the entire range and return 1 on success or 0 on a fault. Supply the write callback for GE transfers. Writes take effect during list execution.

Start each list with `eop_psp_producer_list`. A stall stops before the next command at that address. Advance the stall or clear it with `eop_psp_producer_resume`. A yield returns control after the command budget. On a pause, drain the SIGNAL or FINISH events, handle the callback in the host, then resume. A completed list leaves its register state in the producer. Supply a display address, stride, pixel format, field and sequence to `eop_psp_producer_finish`.

When a field contains no new GE commands and repeats the same display address, stride and format, the PSP producer sets `NGE_FRAME_REPEAT`. The display record and current field number are still available. Hosts that retain their previously presented picture may reuse it on those fields. Change the display address, stride or format and the producer will request a fresh presentation. The first display after a reset also requests a fresh presentation. If you use the in-tree decoder directly, enable `NgeOptions.repeat_display` and call `nge_dec_invalidate_mem` when replacing the consumer or restoring memory.

A game can copy part of a render target into main memory or free video memory and use it from there: a screen corner put aside, the picture behind a menu, a tiny version of the screen laid over it as a glow. Guest memory never receives those pixels. The producer marks a texture (`NGE_TEX_COPY_HINT`) or a transfer (`NGE_TRANSFER_FROM_COPY`) while its memory still holds exactly what such a copy wrote, and the renderer then uses the picture it kept.

A host that opens the window for a PSP game sets `EOP_CONSOLE=psp` first. The menu then lists the PSP's buttons and the window opens in the shape of its picture. While the game's on-screen keyboard is up, call `nimbus_psp_graphics_typing(session, 1, units, capacity)` once per field to receive what the player types as UTF-16 code units, with 8 for Backspace and 13 for Enter. Pass 0 once it is closed.

The PSP offscreen reader reuses a per-context staging buffer after a successful unmap. `eop_read_rgba8` writes opaque pixels directly into the supplied destination, which can be unaligned. Keep a buffer sized to the returned dimensions across calls. The renderer's internal GE target reads still preserve alpha.

## GBA

Start each frame with `eop_gba_producer_begin`. Feed lines 0 through 159 in order. Each line supplies 96 KiB of VRAM, a 1 KiB palette, 1 KiB of OAM, the I/O register bytes defined in `agb_frame.h` and a machine tick. The producer coalesces unchanged state into spans. Changing DISPSTAT or VCOUNT alone leaves a span intact.

Use `eop_gba_producer_line_versioned` when the host tracks every write to the 24 video-memory pages, palette and OAM. If a BG2/BG3 reference register is rewritten with the same value, call `eop_gba_producer_touch_affine` before the affected line. Finish the 160-line packet with `eop_gba_producer_finish`.

## GameCube

An NGXF packet stores the 32-byte header, the FIFO bytes and an optional RAM block in that order. Keep the header little-endian and the original FIFO and guest bytes in console order. Supply one final display copy. Array references, palettes, textures and display lists must resolve inside the supplied RAM range or to an earlier texture copy in the same frame.

The usual `eop_open("gc", scale)` uses the build defaults. For explicit choices use `eop_gc_open(scale, flags, cache)`. Combine `EOP_GC_GPU_TEXTURES` for GPU tile decoding, `EOP_GC_COMPACT_VERTICES` for reduced vertex storage and `EOP_GC_ROUND_BLENDS` for an extra rounding step when a draw depends on a prior blended result in a reduced-precision surface. Zero flags select CPU decoding, fixed vertices and the blend unit's normal precision. Choices belong to the context.

### Carry a copy into guest memory

Before submitting, use `eop_gc_capture_copies` to select texture copies, the YUYV display copy or both. Capture is off by default. After a successful submission, query `eop_gc_copy_count`, then use `eop_gc_read_copy` to get the descriptor and data for each index in order. The latest accepted copies survive a refused packet.

The returned rows are contiguous. The destination stride in RAM can be larger or smaller. Write rows in command order and preserve bytes between them. This C helper checks the end of the last row with widened arithmetic.

```c
#include <providence/gx_copy.h>
#include <stdlib.h>
#include <string.h>

static int store_copy(EopContext *gc, unsigned i, unsigned char *ram, size_t size) {
    EopGcCopyInfo info;
    size_t bytes = 0;
    if (!ram || !eop_gc_read_copy(gc, i, &info, NULL, 0, &bytes) ||
        !info.rows || !info.row_bytes ||
        (uint64_t)info.address + (uint64_t)(info.rows - 1) * info.stride +
            info.row_bytes > size) return 0;
    unsigned char *src = malloc(bytes);
    if (!src) return 0;
    int ok = eop_gc_read_copy(gc, i, &info, src, bytes, &bytes);
    if (ok) {
        for (uint32_t row = 0; row < info.rows; ++row) {
            memcpy(ram + info.address + (size_t)row * info.stride,
                   src + (size_t)row * info.row_bytes, info.row_bytes);
        }
    }
    free(src);
    return ok;
}
```

Use the updated bytes in the RAM block of a later NGXF packet. For textures each row holds complete GX tiles, including any edge padding. For a display copy each row holds packed YUYV pixel pairs. At greater internal scales the capture uses console dimensions.


## Scope of this interface

The host supplies the graphics hardware input, including display timing, addresses and any data written by the emulated CPU. The examples exercise concrete rendering behavior on Vulkan. They do not establish accuracy on every physical console or compatibility with every title.

- **GameCube**. A single NGXF packet ends with one display copy. Nested display lists, invalid list alignment and unresolved RAM ranges are refused. Field mode combined with half or vertical scaling is outside the current copy path. RGB565 storage uses 5/6/5 color precision. In that mode the offscreen path models 16-bit depth comparison and clears for modes 0 through 3. The far compression table is inferred. Inverted modes keep 24-bit comparisons. Three-sample antialiasing, the result of Z copies from a 16-bit target and depth reinterpretation on a format change remain unverified. Blend rounding is optional and applies between dependent draws. A native-scale readback is the best starting point for byte comparisons.
- **PS2**. The producer accepts arbitrated GIF bytes. VIF decoding, VU execution and DMA scheduling stay in the host. Render-target downloads require an attached renderer, a resolvable color surface and a supported 16-, 24- or 32-bit storage format. CPU-visible local copies require compatible pixel sizes. Local copies follow the four TRXPOS scan directions, including when source and destination overlap. Rectangles crossing the 2048-coordinate boundary are refused. A packet containing only later references to retained uploads needs its earlier packets.
- **PSP**. The host schedules lists and supplies memory callbacks. The producer exposes stall, yield and pause handling. The event queue retains its latest 64 notifications. Check the sealed packet for the full event sequence. Unsupported commands or a failed guest read invalidate the in-progress list and require a reset.
- **GBA**. Feed a complete line-ordered field. The producer captures video state at line granularity. A host using version counters must report memory changes, including changes made by DMA and restored states.
