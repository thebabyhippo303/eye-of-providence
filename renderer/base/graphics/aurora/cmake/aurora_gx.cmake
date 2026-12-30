# Optional build-time embedded APIS AI upscaler weights (kept out of git; external .bin files still work at runtime).
set(EOP_SCOUT_WEIGHTS_BIN "$ENV{EOP_SCOUT_WEIGHTS_BIN}" CACHE FILEPATH "Optional path to scout_v21_final.bin to embed in aurora_gx")
set(EOP_WORKER_WEIGHTS_BIN "$ENV{EOP_WORKER_WEIGHTS_BIN}" CACHE FILEPATH "Optional path to worker_v2_final.bin to embed in aurora_gx")
set(EOP_AI_WEIGHTS_EMBED_CPP "${CMAKE_BINARY_DIR}/generated/eop_ai_weights_embed.cpp")
if(EOP_SCOUT_WEIGHTS_BIN OR EOP_WORKER_WEIGHTS_BIN)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(_eop_embed_deps "${CMAKE_CURRENT_LIST_DIR}/embed_ai_weights.py")
    if(EOP_SCOUT_WEIGHTS_BIN AND EXISTS "${EOP_SCOUT_WEIGHTS_BIN}")
        list(APPEND _eop_embed_deps "${EOP_SCOUT_WEIGHTS_BIN}")
    endif()
    if(EOP_WORKER_WEIGHTS_BIN AND EXISTS "${EOP_WORKER_WEIGHTS_BIN}")
        list(APPEND _eop_embed_deps "${EOP_WORKER_WEIGHTS_BIN}")
    endif()
    add_custom_command(
        OUTPUT "${EOP_AI_WEIGHTS_EMBED_CPP}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_LIST_DIR}/embed_ai_weights.py"
                --scout "${EOP_SCOUT_WEIGHTS_BIN}"
                --worker "${EOP_WORKER_WEIGHTS_BIN}"
                --out "${EOP_AI_WEIGHTS_EMBED_CPP}"
        DEPENDS ${_eop_embed_deps}
        COMMENT "Generating embedded APIS AI upscaler weights source"
        VERBATIM
    )
else()
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated")
    file(WRITE "${EOP_AI_WEIGHTS_EMBED_CPP}"
        "// Stub embedded AI weights (no EOP_SCOUT_WEIGHTS_BIN / EOP_WORKER_WEIGHTS_BIN provided)
"
        "#include <cstddef>
#include <cstdint>
"
        "namespace aurora::gfx::ai_upscale {
"
        "const uint8_t* embedded_scout_weights_data() { return nullptr; }
"
        "size_t embedded_scout_weights_size() { return 0; }
"
        "const uint8_t* embedded_worker_weights_data() { return nullptr; }
"
        "size_t embedded_worker_weights_size() { return 0; }
"
        "}  // namespace aurora::gfx::ai_upscale
")
endif()

add_library(aurora_gx STATIC
        lib/gfx/clear.cpp
        lib/gfx/common.cpp
        lib/gfx/depth_peek.cpp
        lib/gfx/depth_resolve.cpp
        lib/gfx/efb_readback.cpp
        lib/gfx/gxcore_draw.cpp
        lib/gfx/lfx_style.cpp
        lib/gfx/plane_capture.cpp
        lib/gfx/pipeline_cache.cpp
        lib/gfx/render_worker.cpp
        lib/gfx/dds_io.cpp
        lib/gfx/tex_copy_conv.cpp
        lib/gfx/gpu_decode.cpp
        lib/gfx/tex_gpu_decode.cpp
        lib/gfx/ai_upscale.cpp
        lib/gfx/scout_v21_upscaler.cpp
        lib/gfx/worker_v2_rt.cpp
        ${EOP_AI_WEIGHTS_EMBED_CPP}
        lib/gfx/tex_palette_conv.cpp
        lib/gfx/texture.cpp
        lib/gfx/texture_format.cpp
        lib/gfx/texture_convert.cpp
        lib/gfx/texture_replacement.cpp
        lib/gx/attr_fmt.cpp
        lib/gx/gx.cpp
        lib/gx/pipeline.cpp
        lib/gx/shader.cpp
        lib/gx/shader_info.cpp
        lib/gfx/png_io.cpp
        lib/gfx/png_io.hpp
)
add_library(aurora::gx ALIAS aurora_gx)
set_target_properties(aurora_gx PROPERTIES FOLDER "aurora")

target_link_libraries(aurora_gx PUBLIC aurora::core dawn::webgpu_dawn xxhash)
target_link_libraries(aurora_gx PRIVATE absl::btree absl::flat_hash_map sqlite3 TracyClient PNG::PNG)
target_compile_definitions(aurora_gx PRIVATE WEBGPU_DAWN)
target_include_directories(aurora_gx PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../../include)  # nimbus/lockfree.hpp (as aurora_core)

# GX core (graphics/gxcore; the root adds it before Aurora when NIMBUS_ENABLE_AURORA_RECOMP is on): gxcore_draw.cpp
# draws the core's plans on this substrate. It needs the core's headers, the C core (the YUYV encoder behind display
# copies into guest RAM) and AURORA_ENABLE_GXCORE, which turns on the gxcore hooks in common.cpp and pipeline_cache.cpp.
# Without the gxcore target this library is the plain Aurora GX.
if (TARGET Nimbus::gxcore)
    target_link_libraries(aurora_gx PRIVATE Nimbus::gxcore Nimbus::core)
    target_compile_definitions(aurora_gx PRIVATE AURORA_ENABLE_GXCORE=1)
endif ()

if(UNIX AND NOT ANDROID AND NOT APPLE)
    target_link_libraries(aurora_gx PRIVATE ${CMAKE_DL_LIBS})
endif()
