// SPDX-License-Identifier: GPL-3.0-only
// Two games, two in-memory stores. Try: ./eop_cache ps2 eye.ngsf
// The second game deliberately draws the same packet to demonstrate isolation.
#include <providence/eop.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Bytes = std::vector<unsigned char>;

struct Game {
  std::mutex mutex;
  std::map<std::string, Bytes> entries;
  size_t hits = 0, stores = 0;
};

// Keys may contain zeros. Keep the entire key and value. Both pointers are
// borrowed for one call, and calls can arrive together on worker threads.
size_t load(const void* key, size_t n, void* dst, size_t capacity, void* user) noexcept try {
  auto& game = *static_cast<Game*>(user);
  std::lock_guard lock(game.mutex);
  auto it = game.entries.find(std::string(static_cast<const char*>(key), n));
  if (it == game.entries.end()) return 0;
  const Bytes& blob = it->second;
  if (dst && capacity >= blob.size()) {
    std::memcpy(dst, blob.data(), blob.size());
    ++game.hits;
  }
  return blob.size(); // The first call asks how much space to allocate.
} catch (...) {
  return 0; // A failed lookup is a miss. Never throw across the C API.
}

void store(const void* key, size_t n, const void* data, size_t size, void* user) noexcept try {
  auto& game = *static_cast<Game*>(user);
  auto* bytes = static_cast<const unsigned char*>(data);
  std::lock_guard lock(game.mutex);
  game.entries.insert_or_assign(std::string(static_cast<const char*>(key), n),
                                Bytes(bytes, bytes + size));
  ++game.stores;
} catch (...) {
  // A host may decline to keep a blob, for example when memory is low.
}

void check(bool ok) {
  if (!ok) throw std::runtime_error(eop_last_error());
}

Bytes play(const char* label, const char* console, const Bytes& packet, Game& game,
           bool allow_writes) {
  game.hits = game.stores = 0; // No context uses this game between visits.
  EopCache cache{&game, load, allow_writes ? store : nullptr};
  std::unique_ptr<EopContext, decltype(&eop_close)> ctx(
      eop_open_cached(console, 1, &cache), eop_close);
  check(ctx != nullptr);
  check(eop_submit(ctx.get(), packet.data(), packet.size()));
  check(eop_wait(ctx.get(), 10000));

  unsigned w = 0, h = 0;
  check(eop_read_rgba8(ctx.get(), nullptr, 0, &w, &h));
  Bytes pixels(size_t(w) * h * 4);
  check(eop_read_rgba8(ctx.get(), pixels.data(), pixels.size(), &w, &h));
  ctx.reset(); // The store must remain alive until eop_close returns.

  std::printf("%-16s  %ux%u  %zu blobs loaded  %zu stored  %zu keys retained\n",
              label, w, h, game.hits, game.stores, game.entries.size());
  return pixels;
}
} // namespace

int main(int argc, char** argv) try {
  if (argc != 3) {
    std::fprintf(stderr, "Usage: eop_cache CONSOLE FRAME\n");
    return 2;
  }
  if (eop_api_version() < EOP_API_VERSION)
    throw std::runtime_error("Update the Eye of Providence library.");
  std::ifstream input(argv[2], std::ios::binary | std::ios::ate);
  std::streamoff length = input.tellg();
  if (length <= 0 || length > 256 * 1024 * 1024)
    throw std::runtime_error("This example needs a readable frame of up to 256 MiB.");
  input.seekg(0);
  Bytes packet(static_cast<size_t>(length));
  if (!input.read(reinterpret_cast<char*>(packet.data()), length))
    throw std::runtime_error("Could not read the whole frame.");

  Game a, b;
  Bytes first = play("Game A", argv[1], packet, a, true);
  Bytes other = play("Game B", argv[1], packet, b, true);
  Bytes again = play("Game A read-only", argv[1], packet, a, false);
  if (first != other || first != again)
    throw std::runtime_error("The pictures differ.");
  std::puts("All three pictures match.");
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "eop_cache: %s\n", e.what());
  return 1;
}
