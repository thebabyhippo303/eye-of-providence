#ifndef AURORA_GFX_H
#define AURORA_GFX_H

#ifdef __cplusplus
#include <cstdint>

extern "C" {
#else
#include "stdint.h"
#endif

#if !defined(NDEBUG) && !defined(AURORA_GFX_DEBUG_GROUPS)
#define AURORA_GFX_DEBUG_GROUPS
#endif

void push_debug_group(const char* label);
void pop_debug_group();

typedef struct {
  uint32_t queuedPipelines;
  uint32_t createdPipelines;
  uint32_t drawCallCount;
  uint32_t mergedDrawCallCount;
  uint32_t lastVertSize;
  uint32_t lastUniformSize;
  uint32_t lastIndexSize;
  uint32_t lastStorageSize;
  uint32_t lastTextureUploadSize;
} AuroraStats;

const AuroraStats* aurora_get_stats();
float aurora_get_fps();

void aurora_enable_vsync(bool enabled);

// Depth readback: one plane of 24-bit Z values per requested frame.
bool aurora_depth_readback_available(void);
void aurora_request_depth_readback(void);
bool aurora_take_depth_readback(const uint32_t** z_plane, uint32_t* w, uint32_t* h);

// Colour framebuffer readback (RGBA8). take returns a newly finished readback once; peek returns the latest rows
// without consuming them.
void aurora_set_continuous_framebuffer_readback(bool always);
void aurora_request_framebuffer_readback(void);
void aurora_pump_framebuffer_readback(void);
bool aurora_peek_framebuffer_readback(const uint8_t** pixels, uint32_t* w, uint32_t* h);
bool aurora_take_framebuffer_readback(const uint8_t** pixels, uint32_t* w, uint32_t* h);
#ifdef __cplusplus
}
#endif

#endif
