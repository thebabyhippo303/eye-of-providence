# GameCube GX window sessions

The library can present a typed GX stream or play raw FIFO bytes in a Vulkan window. A window uses process-wide display resources. Close it before opening the next one in the same process. Independent [offscreen contexts](../HOSTS.md) do not need a window.

## Run both clients

From the unpacked Linux package, use separate writable directories for the two windows.

```sh
mkdir -p typed-window fifo-window
./bin/eop_gx_session_host typed-window
./bin/eop_gx_fifo_host share/eye-of-providence/observatory.ngxf fifo-window
```

The [typed client](../examples/gx_session_host.c) draws a gold square moving above a fixed bar. With no frame count it paces 240 frames for viewing. Supply a positive frame count to exercise the stream without the demo delay.

The [FIFO client](../examples/gx_fifo_host.c) first validates and renders the NGXF packet offscreen. It queries the display copy to learn its physical XFB address, loads the packet's guest memory into a 24 MiB RAM buffer and submits the FIFO to a window. Only the FIFO bytes go into the stream. The optional last argument specifies the frame count.

## Window startup

![The Eye of Providence loading screen in the typed GX example](gx-startup.png)

Both window clients show the [animated eye over the lake](../renderer/base/native/sagas/providence_loading.hpp) while the renderer starts. The artwork uses the existing UI draw list. It needs no external image files or scene packets. The first launch may also measure vertex decoding. The renderer adds no fixed splash delay.

If your host prepares memory after opening the window, open with `NULL, 0` and call `sagas_gx_loading_progress(window, "Loading geometry", 0.37)` as work advances. A negative fraction displays a moving indicator until you know the total. Attach RAM with `sagas_gx_graphics_attach_ram` and call `sagas_gx_loading_wait` when the host is ready. Shader and HD texture work have separate counters when those jobs are present. Offscreen replay never draws this screen.

## In-session controls

Press **F1** or **Escape** in either window client to open the renderer menu. The eye, lake and stars come from the [same drawing code](../renderer/base/native/sagas/providence_art.hpp) as the startup scene. Hosts can supply their game title through `NIMBUS_GAME_TITLE`. The menu works without a title, a launcher or an image pack.

![The Eye of Providence Performance page](gx-menu.png)

| Action | Keyboard | Controller |
| --- | --- | --- |
| Open or resume | F1 or Escape | Menu button |
| Change page | [ or ] | Left or right shoulder |
| Move and select | Arrow keys and Enter | D-pad and A |
| Adjust a value | Left or right arrow | Left or right on the D-pad |
| Go back | Backspace | B |

**F3** toggles the performance overlay. A fresh standalone session starts with the picture clear. Pressing F3 with no rows selected shows an FPS readout for that session. Press it again to hide the readout. This shortcut leaves the saved selection alone.

![Compact FPS readout over the included observatory scene](gx-fps.png)

Open **Performance** to select frame rate, speed, maximum speed, thread loads, frame time, screen rate and internal resolution. Choose the corner and size there too. The menu reads and writes the existing `user/settings.ini` and `user/performance.ini` under the host's output directory. Some values come from the host. A dash means there is no sample yet. The overlay hides while the menu is open.

## Typed command flow

1. Include `providence/gx_session.h` and `providence/gx_api.h`. Request the function table with `nimbus_gx_api(NIMBUS_GX_API_VERSION)`. Check the result, version and size before dereferencing it.
2. Call `sagas_gx_graphics_open` with the guest RAM pointer, byte count, output directory and backend name `vulkan`. Check the result before calling `sagas_gx_loading_wait`. Keep RAM alive through session close.
3. Call `api->attach(window)` once. Use `ngx_bp`, `ngx_cp`, `ngx_xf` and `ngx_xf_indexed` for state. Pass FIFO-order vertex bytes to `ngx_draw`. The table also supports display-list calls and vertex invalidation.
4. Finish each field with the display copy, publish the typed records with `api->publish(stream)`, then present that copy with `sagas_gx_stream_present(window, xfb_address)`.
5. Poll `sagas_gx_graphics_closed`. At shutdown, drain outstanding stream input with `sagas_gx_stream_sync` if the session is still healthy. Detach the typed stream, close the window and release host RAM. Stream sync waits for command consumption and decoding. A presentation count alone cannot prove visible output.

## Raw command flow

The default Linux package includes the FIFO decoder. Send console bytes to `sagas_gx_stream_write` and follow a field's display copy with `sagas_gx_stream_present`. The writes are queued. A command can cross write boundaries. The reference client chunks input at 1 MiB to stay within the 32 MiB queue, whose entries also include a header and padding.

The synchronous `sagas_gx_graphics_feed` call is for one complete command. Keep it separate from asynchronous streaming. A build made with `-DNIMBUS_GX_NO_FIFO=ON` omits the raw window client and accepts typed window input only. Offscreen NGXF replay still uses its own decoder.

## Window and offscreen behavior

Both paths share the GX planner and bitwise pixel shaders. An operation such as XOR needs the previous color. The renderer copies the destination on the GPU before the next dependent primitive, including between overlapping triangles in the same draw. Disjoint rectangles can share a snapshot. With 4× host multisampling, the window reads each sample before resolving the displayed pixel. This option is independent of the console's RGB565 antialiasing mode.

A display copy can remain cached for presentation while a host supplies tiled texture data at the same guest address. Texture sampling uses the RAM data in that case. Texture copies retain their own GPU contents until the guest replaces the backing data. Use `providence/gx_copy.h` on the offscreen path to read tiled bytes or YUYV rows back into host memory.

The window applies presentation settings, field stabilization and optional visual effects. Scaling an existing image to fill a larger window uses linear filtering. A larger internal rendering scale rasterizes more samples. Offscreen rendering has separate indirect texture sampling, sampler bias and pixel-format handling. For a reproducible comparison, use identical input, internal scale and sample settings.

See the [optional window tests](../BUILD.md#tests-and-packaging) for an end-to-end check. The diagnostic capture records the full internal EFB including the rows outside the displayed rectangle.

## Interface checks

`gx_session_signatures` in CTest compiles the session definitions against the installed declarations. `bash tests/gx_session_exports.sh PREFIX` compares the public producer, packet and GX declarations with the dynamic symbol table, then builds an outside C client. The test lists other legacy symbols separately.
