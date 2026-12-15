/* SPDX-License-Identifier: GPL-3.0-only */
/* Replay the same self-contained NGXF packet through the offscreen and windowed GX interfaces.
 * Read the physical display address from the packet's own GX copy instead of assuming a framebuffer location. */
#define _POSIX_C_SOURCE 200809L
#include <providence/eop.h>
#include <providence/gx_frame.h>
#include <providence/gx_copy.h>
#include <providence/gx_session.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { RAM_BYTES = 24u << 20, FIFO_MAX = 64u << 20, CHUNK = 1u << 20 };

static int number(const char* arg, unsigned long limit, unsigned* result) {
  char* end = NULL;
  errno = 0;
  unsigned long value = strtoul(arg, &end, 0);
  if (errno || end == arg || *end || value > limit) return 0;
  *result = (unsigned)value;
  return 1;
}

static unsigned char* load(const char* path, EopGxHeader* h, size_t* size) {
  FILE* f = fopen(path, "rb");
  if (!f) { perror(path); return NULL; }
  unsigned char* data = NULL;
  if (fread(h, 1, sizeof *h, f) != sizeof *h || memcmp(h->magic, EOP_GX_MAGIC, 8) ||
      h->version != EOP_GX_VERSION || h->reserved[0] || h->reserved[1] ||
      !h->fifo_bytes || h->fifo_bytes > FIFO_MAX || h->ram_bytes > RAM_BYTES ||
      (h->ram_bytes && h->ram_base > RAM_BYTES - h->ram_bytes)) {
    fputs("Need an NGXF v1 packet whose memory block fits in the 24 MiB host RAM.\n", stderr);
    goto done;
  }
  size_t tail = (size_t)h->fifo_bytes + h->ram_bytes;
  data = malloc(sizeof *h + tail);
  if (!data) { fputs("Cannot allocate packet memory.\n", stderr); goto done; }
  memcpy(data, h, sizeof *h);
  if (fread(data + sizeof *h, 1, tail, f) != tail || fgetc(f) != EOF || ferror(f)) {
    fputs("Packet length does not match the header.\n", stderr);
    free(data);
    data = NULL;
    goto done;
  }
  *size = sizeof *h + tail;
done:
  fclose(f);
  return data;
}

static int check_packet(const void* packet, size_t bytes, unsigned* xfb) {
  EopContext* ctx = eop_open("gc",1);
  EopGcCopyInfo info;
  size_t native_bytes = 0;
  int ok = ctx && eop_gc_capture_copies(ctx,EOP_GC_CAPTURE_DISPLAY) && eop_submit(ctx,packet,bytes) &&
           eop_wait(ctx,10000) && eop_gc_copy_count(ctx)==1 &&
           eop_gc_read_copy(ctx,0,&info,NULL,0,&native_bytes);
  if (!ok) {
    fprintf(stderr,"Offscreen GX refused the packet. %s\n",eop_last_error());
  } else if (!info.rows || !info.row_bytes || !(info.flags & EOP_GC_COPY_DISPLAY) ||
             (uint64_t)info.address + (uint64_t)(info.rows-1u)*info.stride + info.row_bytes > RAM_BYTES) {
    fputs("The display copy is outside the host's 24 MiB RAM.\n",stderr);
    ok = 0;
  } else {
    *xfb = info.address;
    printf("Offscreen GX accepted a %ux%u display copy of %zu bytes.\n",info.width,info.height,native_bytes);
  }
  eop_close(ctx);
  return ok;
}

int main(int argc, char** argv) {
  unsigned xfb = 0, frames = 240;
  if ((argc != 3 && argc != 4) ||
      (argc == 4 && (!number(argv[3],1000000,&frames) || !frames))) {
    fprintf(stderr, "Use %s INPUT.ngxf OUTPUT_DIRECTORY [FRAMES]\n",argv[0]);
    return 2;
  }
  EopGxHeader header;
  size_t bytes = 0;
  unsigned char* packet = load(argv[1],&header,&bytes);
  if (!packet) return 1;
  int ok = 0;
  void* window = NULL;
  unsigned char* ram = NULL;
  if (!check_packet(packet,bytes,&xfb)) goto done;
  const unsigned char* fifo = packet + sizeof header;
  ram = calloc(1,RAM_BYTES);
  if (!ram) { fputs("Cannot allocate guest RAM.\n",stderr); goto done; }
  if (header.ram_bytes) memcpy(ram + header.ram_base,fifo + header.fifo_bytes,header.ram_bytes);
  window = sagas_gx_graphics_open(ram,RAM_BYTES,argv[2],"vulkan");
  if (!window || !sagas_gx_loading_wait(window)) {
    fputs("Cannot open a GX window. Check the display, driver and output directory.\n",stderr);
    goto done;
  }
  unsigned count = 0;
  for (; count < frames && !sagas_gx_graphics_closed(window); ++count) {
    /* Only submit console bytes. The packet header and RAM block never enter the FIFO. */
    for (unsigned offset = 0; offset < header.fifo_bytes;) {
      unsigned n = header.fifo_bytes - offset;
      if (n > CHUNK) n = CHUNK;
      sagas_gx_stream_write(window, fifo + offset, n);
      offset += n;
    }
    sagas_gx_stream_present(window,xfb);
    const struct timespec delay = {0,16666667};
    nanosleep(&delay,NULL);
  }
  if (!sagas_gx_graphics_closed(window)) sagas_gx_stream_sync(window);
  printf("Submitted %u GX frames to XFB 0x%08x.\n",count,xfb);
  ok = count == frames && !sagas_gx_graphics_closed(window);
done:
  if (window) sagas_gx_graphics_close(window);
  free(ram);
  free(packet);
  return ok ? 0 : 1;
}
