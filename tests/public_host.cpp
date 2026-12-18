// SPDX-License-Identifier: GPL-3.0-only
// Exercise the same C ABI used by external hosts, without private renderer headers.
#include <providence/eop.h>
#include <providence/frame_queue.h>
#include <providence/raster_frame.h>
#include <providence/gx_copy.h>
#include <cstdint>
#include <png.h>
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Bytes = std::vector<unsigned char>;
using Context = std::unique_ptr<EopContext, decltype(&eop_close)>;

void require(bool condition, const char* description) {
  if (!condition) throw std::runtime_error(std::string(description) + " " + eop_last_error());
}
void refused(int result) {
  require(!result && *eop_last_error(), "Expected a refusal with a diagnostic.");
}
Bytes packet(const char* name) {
  std::ifstream file(name, std::ios::binary);
  Bytes data((std::istreambuf_iterator<char>(file)), {});
  require(!data.empty(), "Cannot read the test packet.");
  return data;
}

Bytes draw(EopContext* context, Bytes data, unsigned width, unsigned height) {
  require(eop_submit(context, data.data(), data.size()), "Submit failed.");
  std::fill(data.begin(), data.end(), 0); // The renderer may no longer borrow these bytes.
  require(eop_wait(context, 10000), "Waiting on the GPU failed.");
  unsigned w = 0, h = 0;
  require(eop_read_rgba8(context, nullptr, 0, &w, &h) && w == width && h == height,
          "Incorrect dimensions.");
  Bytes pixels(size_t(w)*h*4, 0x4a);
  refused(eop_read_rgba8(context, pixels.data(), pixels.size()-1, &w, &h));
  require(w == width && h == height && std::all_of(pixels.begin(), pixels.end(),
          [](auto c) { return c == 0x4a; }), "Short buffer or its dimensions were corrupted.");
  require(eop_read_rgba8(context, pixels.data(), pixels.size(), &w, &h), "Readback failed.");
  for (size_t i=3; i<pixels.size(); i+=4)
    require(pixels[i] == 255, "Unexpected transparency in the displayed picture.");
  return pixels;
}

// Convert the reference producer's records-first layout to the layout used by
// a live GS collector. Vertex and upload addresses are relative to the blob.
// Use the public packet and image for every console. Rejections, frame
// ownership and pixel reuse must work in both modes.
void queued(EopContext* ctx, const Bytes& source, const Bytes& reference, bool threaded) {
  EopFrameQueue queue{};
  uint8_t* front = nullptr;
  size_t capacity = 0;
  require(eop_queue_init(&queue,threaded)==int(threaded), "Queue initialization failed.");
  require(!eop_queue_receive(&queue,0), "Empty queue returned a frame.");
  for (uint64_t field=1; field<=3; ++field) {
    require(eop_queue_send(&queue,ctx,source.data(),source.size(),field,1), "Could not enqueue.");
    require(!eop_queue_send(&queue,ctx,source.data(),source.size(),field,1), "Overwrote an outstanding packet.");
    require(!eop_queue_swap_pixels(&queue,&front,&capacity), "Took pixels while busy.");
    const EopFrameResult* result=eop_queue_receive(&queue,0);
    if (!result) result=eop_queue_receive(&queue,1);
    require(result && result->accepted && result->valid && result->field==field &&
            result->packet==source.data(), "Incorrect queue result.");
    require(size_t(result->width)*result->height*4==reference.size(), "Wrong picture size.");
    require(eop_queue_swap_pixels(&queue,&front,&capacity) && capacity>=reference.size(), "No front buffer.");
    require(!eop_queue_swap_pixels(&queue,&front,&capacity), "Consumed a result twice.");
    require(std::equal(reference.begin(),reference.end(),front), "Queued picture changed.");
    require(eop_queue_send(&queue,ctx,source.data(),1,field,1), "Could not enqueue short frame.");
    result=eop_queue_receive(&queue,1);
    require(result && !result->accepted && !result->valid && result->error[0], "Missing failure details.");
    require(std::equal(reference.begin(),reference.end(),front), "Failure changed the caller's picture.");
  }
  require(eop_queue_send(&queue,ctx,source.data(),source.size(),9,1), "Could not submit final frame.");
  eop_queue_destroy(&queue); // also waits for the last outstanding packet
  std::free(front);
}

void gs_layouts(EopContext* ctx, const Bytes& src, unsigned width, unsigned height, const Bytes& expected) {
  NimbusGsFrameHeader h{};
  require(src.size() >= sizeof h, "Short GS reference.");
  std::memcpy(&h, src.data(), sizeof h);
  require(h.blob_offset == sizeof h + h.record_bytes && h.blob_offset + h.blob_bytes == src.size() &&
          !(h.blob_bytes & 15u) && h.blob_bytes > 0, "Unexpected GS reference layout.");
  Bytes alternate = src;
  std::rotate(alternate.begin()+sizeof h, alternate.begin()+h.blob_offset, alternate.end());
  h.blob_offset = sizeof h;
  std::memcpy(alternate.data(), &h, sizeof h);
  require(draw(ctx,alternate,width,height) == expected, "Live GS layout produced different pixels.");
  auto reject = [&](NimbusGsFrameHeader bad) {
    std::memcpy(alternate.data(), &bad, sizeof bad);
    refused(eop_submit(ctx,alternate.data(),alternate.size()));
  };
  auto bad = h;
  ++bad.blob_bytes;  // aligned records would cross the end of the packet
  reject(bad);
  bad = h;
  bad.blob_bytes = UINT32_MAX;
  reject(bad);
  bad = h;
  bad.blob_offset = sizeof h + 8; // neither layout
  reject(bad);
  bad = h;
  ++bad.record_bytes;
  reject(bad);
}

void gc_copies(EopContext* ctx, const Bytes& src, unsigned width, unsigned height, const Bytes& expected) {
  require(eop_gc_copy_count(ctx)==0, "Capture must be disabled by default.");
  refused(eop_gc_capture_copies(ctx,4u));
  require(eop_gc_capture_copies(ctx,EOP_GC_CAPTURE_DISPLAY), "Cannot enable display copies.");
  require(draw(ctx,src,width,height)==expected, "Capture changed rendered pixels.");
  require(eop_gc_copy_count(ctx)==1, "Expected a single display copy.");
  EopGcCopyInfo info{};
  size_t bytes = 0;
  require(eop_gc_read_copy(ctx,0,&info,nullptr,0,&bytes), "Cannot query display copy.");
  require(bytes==size_t(width)*height*2 && info.address==0x100000 &&
          info.width==width && info.height==height && info.row_bytes==width*2 &&
          info.rows==height && info.stride==width*2 && (info.flags&EOP_GC_COPY_DISPLAY),
          "Wrong GX display descriptor.");
  Bytes buffer(bytes,0x47);
  refused(eop_gc_read_copy(ctx,0,&info,buffer.data(),buffer.size()-1,&bytes));
  require(bytes==buffer.size() && std::all_of(buffer.begin(),buffer.end(),[](auto c){return c==0x47;}),
          "Short GX destination was touched.");
  require(eop_gc_read_copy(ctx,0,&info,buffer.data(),buffer.size(),&bytes), "Display copy failed.");
  refused(eop_submit(ctx,src.data(),src.size()-1));
  Bytes again(bytes);
  require(eop_gc_read_copy(ctx,0,&info,again.data(),again.size(),&bytes) && again==buffer,
          "A refused frame changed a committed display copy.");
  refused(eop_gc_read_copy(ctx,1,&info,nullptr,0,&bytes));
  require(!bytes && !info.row_bytes, "Missing GX copy left stale metadata.");
  require(eop_gc_capture_copies(ctx,0), "Cannot disable capture.");
}

void replay(const char* console, const char* input, const char* edited, const char* preview) {
  png_image image{};
  image.version = PNG_IMAGE_VERSION;
  require(png_image_begin_read_from_file(&image, preview), "Cannot read the reference PNG.");
  image.format = PNG_FORMAT_RGBA;
  const unsigned width = image.width, height = image.height;
  Bytes reference(PNG_IMAGE_SIZE(image));
  require(png_image_finish_read(&image,nullptr,reference.data(),0,nullptr), "PNG decode failed.");
  png_image_free(&image);

  Context ctx(eop_open(console,1), eop_close);
  require(bool(ctx), "Open failed.");
  unsigned w = 1, h = 1;
  refused(eop_read_rgba8(ctx.get(), nullptr, 0, &w, &h));
  require(!w && !h, "Empty context reported a picture.");
  const auto source = packet(input);
  refused(eop_submit(ctx.get(), nullptr, source.size()));
  refused(eop_submit(ctx.get(), source.data(), source.size()/2));
  auto wrong = source;
  wrong[0] ^= 0x40;
  refused(eop_submit(ctx.get(), wrong.data(), wrong.size()));
  auto first = draw(ctx.get(), source, width, height);
  if (!std::strcmp(console, "psp")) {
    // The 480-pixel rows have 128 bytes of GPU padding. Exercise a second
    // read of the same picture and the same staging buffer with an odd address.
    Bytes guarded(first.size() + 2, 0xa7);
    for (int i = 0; i < 3; ++i) {
      std::fill(guarded.begin() + 1, guarded.end() - 1, 0x31);
      require(eop_read_rgba8(ctx.get(), guarded.data()+1, first.size(), &w, &h),
              "Repeated PSP readback failed.");
      require(w == width && h == height && guarded.front() == 0xa7 && guarded.back() == 0xa7,
              "PSP readback overwrote a guard byte or returned incorrect dimensions.");
      require(std::equal(first.begin(), first.end(), guarded.begin()+1),
              "Unaligned PSP readback changed the picture.");
    }
  }
  if (!std::strcmp(console,"ps2")) gs_layouts(ctx.get(),source,width,height,first);
  if (!std::strcmp(console,"gc")) {
    gc_copies(ctx.get(),source,width,height,first);
    Context explicit_gc(eop_gc_open(1,EOP_GC_GPU_TEXTURES|EOP_GC_COMPACT_VERTICES|EOP_GC_ROUND_BLENDS,nullptr),eop_close);
    require(bool(explicit_gc), "Cannot open the alternate GX context.");
    require(draw(explicit_gc.get(),source,width,height)==first, "GX options changed the reference colors.");
  }
  auto other = draw(ctx.get(), packet(edited), width, height);
  if (!std::strcmp(console,"gc"))
    require(eop_gc_copy_count(ctx.get())==0, "Disabled capture kept a previous copy.");
  auto last = draw(ctx.get(), source, width, height);
  require(first == last, "Replaying the original after an edit changed pixels.");
  require(first != other, "The named edit failed to change the picture.");
  queued(ctx.get(),source,first,false);
  queued(ctx.get(),source,first,true);
  int largest = 0;
  for (size_t i=0; i<first.size(); ++i)
    largest = std::max(largest, std::abs(int(first[i]) - int(reference[i])));
  require(largest <= 1, "Reference error exceeded one channel level.");
  std::printf("%s %ux%u, maximum difference %d, edit and restore passed\n", console, width, height, largest);
  ctx.reset();
  require(*eop_last_error() == 0, "Teardown failed.");
}
}  // namespace

int main(int argc, char** argv) try {
  require(eop_api_version() >= EOP_API_VERSION, "Incompatible library.");
  if (argc == 5) {
    replay(argv[1],argv[2],argv[3],argv[4]);
  } else {
    // CTest provides an empty Vulkan driver list for this process.
    require(argc == 1, "Expected CONSOLE INPUT EDIT PREVIEW.");
    refused(eop_open(nullptr, 1) != nullptr);
    refused(eop_open("unknown", 1) != nullptr);
    refused(eop_open("ps2", 0) != nullptr);
    refused(eop_open("ps2", UINT_MAX) != nullptr);
    refused(eop_gc_open(1, 8, nullptr) != nullptr);
    refused(eop_open("ps2", 1) != nullptr);
    refused(eop_wait(nullptr, 0));
    refused(eop_submit(nullptr, nullptr, 0));
    eop_close(nullptr);
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
