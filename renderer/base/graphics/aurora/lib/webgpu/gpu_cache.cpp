#include <atomic>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <string>
#include <filesystem>
#include <vector>

#include "../fs_helper.hpp"
#include "../internal.hpp"
#include "../sqlite_utils.hpp"

#include <sqlite3.h>
#include <fmt/format.h>
#if defined(AURORA_CACHE_USE_ZSTD)
#include <zstd.h>
#endif
#define XXH_STATIC_LINKING_ONLY
#include <xxhash.h>

namespace aurora::webgpu {
static Module Log("aurora::gpu::cache");

static sqlite3* db;
static sqlite3_stmt* load_stmt;
static sqlite3_stmt* store_stmt;
static bool cache_broken;
static std::mutex cache_mutex;
// 2.0 GS B0: age-based prune. Every key loaded or stored gets this session's number in cache_use (once per key per session); at open,
// rows unused for kKeepSessions sessions of this game are deleted. No game-id prefixes, no dependence on when a front end creates
// its pipelines (the 1.9 prune deleted everything not touched before aurora's warm-up drained: gecore, gscore and GBA rows).
static constexpr int64_t kKeepSessions = 30;
static int64_t cache_session = 0;
static sqlite3_stmt* use_stmt;
struct KeyHashEq { bool operator()(const XXH128_hash_t& a, const XXH128_hash_t& b) const { return a.low64 == b.low64 && a.high64 == b.high64; } };
struct KeyHashHash { size_t operator()(const XXH128_hash_t& k) const { return static_cast<size_t>(k.low64 ^ (k.high64 * 0x9E3779B97F4A7C15ull)); } };
static std::unordered_set<XXH128_hash_t, KeyHashHash, KeyHashEq> cache_keys_marked;
#if defined(AURORA_CACHE_USE_ZSTD)
static std::vector<uint8_t> compress_buffer;
#endif

constexpr int CACHE_SCHEMA = 2;
// % of rows pruned to trigger a full VACUUM
constexpr uint64_t VacuumPrunePercentThreshold = 25;

// AOT first launch: cache_switch_dir() names another folder than g_config.cachePath; capture: see gpu.hpp.
static std::string cache_dir_override;
static std::atomic<uint64_t> stat_hits{0}, stat_misses{0}, stat_stores{0};   // cache_counts(): rows Dawn took / asked for in vain / wrote
static bool replaying = false;                                                // cache_capture_write(): its stores are copies, not counted
static bool capture_on = false;
static std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> captured;   // (cache key, value) as Dawn gave them
static void capture_row(const void* key, size_t keySize, const void* value, size_t valueSize) {
  if (!capture_on || !key || !value) return;
  const auto* k = static_cast<const uint8_t*>(key); const auto* v = static_cast<const uint8_t*>(value);
  captured.emplace_back(std::vector<uint8_t>(k, k + keySize), std::vector<uint8_t>(v, v + valueSize));
}

static std::filesystem::path cache_path() {
  if (!cache_dir_override.empty()) return std::filesystem::path{reinterpret_cast<const char8_t*>(cache_dir_override.c_str())} / "dawn_cache.db";
  return std::filesystem::path{reinterpret_cast<const char8_t*>(g_config.cachePath)} / "dawn_cache.db";
}

static void init_abort() {
  cache_broken = true;
  sqlite3_close(db);
  db = nullptr;
}

static int check(int ret) {
  if (ret != SQLITE_OK) {
    Log.error("SQLite operation failed: {}", sqlite3_errmsg(db));
  }

  return ret;
}

static bool ensure_schema_up_to_date() {
  sqlite::Transaction tx(db, Log, true);
  if (!tx) {
    Log.error("Failed to open schema check transaction", sqlite3_errmsg(db));
    return false;
  }

  auto ret = sqlite::exec(db, "CREATE TABLE IF NOT EXISTS aurora_schema(value INTEGER);");
  if (ret != SQLITE_OK) {
    Log.error("Failed to create schema table: {}", sqlite3_errmsg(db));
    return false;
  }

  bool match = false;
  auto cmd = fmt::format("SELECT * FROM aurora_schema WHERE value = {}", CACHE_SCHEMA);
  ret = sqlite::exec(db, cmd.c_str(), [&match](int, char**, char**) { match = true; }, nullptr);
  if (ret != SQLITE_OK) {
    Log.error("Failed to check schema table: {}", sqlite3_errmsg(db));
    return false;
  }

  if (match) {
    return true;
  }

  cmd = fmt::format(
      R"(DROP TABLE IF EXISTS cache;
CREATE TABLE cache (
  key BLOB PRIMARY KEY NOT NULL,
  value BLOB NOT NULL,
  size INTEGER NOT NULL,
  compressed INTEGER NOT NULL
);
DELETE FROM aurora_schema;
INSERT INTO aurora_schema VALUES ({});)",
      CACHE_SCHEMA);
  ret = sqlite::exec(db, cmd.c_str());
  if (ret != SQLITE_OK) {
    Log.error("Failed to update schema: {}", sqlite3_errmsg(db));
    return false;
  }

  tx.commit();
  return true;
}

static std::optional<uint64_t> select_uint64(const char* sql);

// 2.0 GS B0: session counter, use table (rows from older builds are seeded as used now, so nothing is lost on upgrade), age prune.
static bool open_session_and_prune() {
  {
    sqlite::Transaction tx(db, Log, true);
    if (!tx) {
      Log.error("Failed to open cache session transaction");
      return false;
    }
    if (sqlite::exec(db, "CREATE TABLE IF NOT EXISTS cache_use(key BLOB PRIMARY KEY NOT NULL, last_session INTEGER NOT NULL);"
                         "CREATE TABLE IF NOT EXISTS aurora_session(value INTEGER NOT NULL);") != SQLITE_OK) {
      Log.error("Failed to create cache use tables: {}", sqlite3_errmsg(db));
      return false;
    }
    cache_session = static_cast<int64_t>(select_uint64("SELECT COALESCE(MAX(value), 0) FROM aurora_session").value_or(0)) + 1;
    const auto cmd = fmt::format("DELETE FROM aurora_session; INSERT INTO aurora_session VALUES ({0});"
                                 "INSERT OR IGNORE INTO cache_use (key, last_session) SELECT key, {0} FROM cache;", cache_session);
    if (sqlite::exec(db, cmd.c_str()) != SQLITE_OK) {
      Log.error("Failed to start cache session: {}", sqlite3_errmsg(db));
      return false;
    }
    tx.commit();
  }
  const uint64_t totalRows = select_uint64("SELECT COUNT(*) FROM cache").value_or(0);
  sqlite3_int64 deleted = 0;
  {
    sqlite::Transaction tx(db, Log, true);
    if (!tx) return false;
    const auto cmd = fmt::format("DELETE FROM cache WHERE key IN (SELECT key FROM cache_use WHERE last_session < {0});"
                                 "DELETE FROM cache_use WHERE last_session < {0} OR key NOT IN (SELECT key FROM cache);",
                                 cache_session - kKeepSessions);
    if (sqlite::exec(db, cmd.c_str()) != SQLITE_OK) {
      Log.error("Failed to prune old Dawn cache rows: {}", sqlite3_errmsg(db));
      return false;
    }
    deleted = sqlite3_changes64(db);
    tx.commit();
  }
  if (sqlite3_prepare_v3(db, "INSERT INTO cache_use (key, last_session) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET last_session = excluded.last_session",
                         -1, SQLITE_PREPARE_PERSISTENT, &use_stmt, nullptr) != SQLITE_OK) {
    Log.error("Failed to prepare cache use statement: {}", sqlite3_errmsg(db));
    return false;
  }
  Log.info("Dawn cache session {}: {} rows, {} unused for {} sessions pruned", cache_session, totalRows, deleted, kKeepSessions);
  if (totalRows != 0 && static_cast<uint64_t>(deleted) * 100ull >= totalRows * VacuumPrunePercentThreshold) {
    if (sqlite::exec(db, "VACUUM;") != SQLITE_OK) Log.warn("Failed to vacuum dawn cache after pruning: {}", sqlite3_errmsg(db));
  }
  return true;
}

// 2.0 GS B0: record that this session used a key (first use per session only). Caller holds cache_mutex.
static void mark_used(const XXH128_hash_t& keyHash) {
  if (use_stmt == nullptr || !cache_keys_marked.insert(keyHash).second) return;
  sqlite3_bind_blob(use_stmt, 1, &keyHash, sizeof(keyHash), SQLITE_TRANSIENT);
  sqlite3_bind_int64(use_stmt, 2, cache_session);
  if (sqlite3_step(use_stmt) != SQLITE_DONE) Log.warn("Failed to record Dawn cache key use: {}", sqlite3_errmsg(db));
  sqlite3_reset(use_stmt);
  sqlite3_clear_bindings(use_stmt);
}

static bool cache_init_core() {
  Log.debug("SQLite version {}", sqlite3_libversion());

  std::string file = fs_path_to_string(cache_path());
  Log.debug("Using dawn cache at {}", file);
  auto ret = sqlite3_open(file.c_str(), &db);
  if (ret != SQLITE_OK) {
    Log.error("Failed to open database: {}", sqlite3_errmsg(db));
    return false;
  }

  // AOT first launch: the cache is shared by all games of a console, so two game processes can have it open at
  // once (a local netplay pair): a writer waits for the other instead of failing.
  sqlite3_busy_timeout(db, 3000);
  // WAL mode + NORMAL = no need for disk syncs, consistent but not durable is fine.
  ret = sqlite::exec(db, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;");
  if (ret != SQLITE_OK) {
    Log.error("Failed to set pragmas: {}", sqlite3_errmsg(db));
    return false;
  }

  if (!ensure_schema_up_to_date()) {
    Log.error("Failed to validate schema");
    return false;
  }

  ret = sqlite3_prepare_v3(db, "SELECT value, size, compressed FROM cache WHERE key = ?", -1, SQLITE_PREPARE_PERSISTENT,
                           &load_stmt, nullptr);
  if (ret != SQLITE_OK) {
    Log.error("Failed to prepare statement: {}", sqlite3_errmsg(db));
    return false;
  }

  ret = sqlite3_prepare_v3(db, "REPLACE INTO cache (key, value, size, compressed) VALUES (?, ?, ?, ?)", -1,
                           SQLITE_PREPARE_PERSISTENT, &store_stmt, nullptr);
  if (ret != SQLITE_OK) {
    Log.error("Failed to prepare statement: {}", sqlite3_errmsg(db));
    return false;
  }

  if (!open_session_and_prune()) {
    Log.warn("Dawn cache session tracking unavailable: rows are kept, nothing is pruned");
  }
  return true;
}

static std::optional<uint64_t> select_uint64(const char* sql) {
  sqlite3_stmt* stmt = nullptr;
  auto ret = sqlite3_prepare_v3(db, sql, -1, 0, &stmt, nullptr);
  if (ret != SQLITE_OK) {
    Log.error("Failed to prepare statement '{}': {}", sql, sqlite3_errmsg(db));
    return std::nullopt;
  }

  std::optional<uint64_t> result;
  ret = sqlite3_step(stmt);
  if (ret == SQLITE_ROW) {
    result = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
  } else if (ret != SQLITE_DONE) {
    Log.error("Failed to execute statement '{}': {}", sql, sqlite3_errmsg(db));
  }

  sqlite3_finalize(stmt);
  return result;
}

static bool cache_init() {
  if (cache_broken) {
    return false;
  }

  if (db) {
    return true;
  }

  if (!cache_init_core()) {
    Log.error("SQLite DB init failed");
    init_abort();
    return false;
  }

  Log.debug("SQLite cache init succeeded");

  return true;
}

// This pinned Dawn stores GL program binaries under this typed cache-key tag.
// Mesa26.0.8 reproduces a driver crash on reloading them. Opt out only these
// entries; translated shader and application pipeline caches remain usable.
static bool skip_gl_program_binary(const void* key, size_t size) {
  const char* opt = std::getenv("AURORA_DISABLE_GL_PROGRAM_BINARY_CACHE");
  if (opt == nullptr || std::strcmp(opt, "1") != 0) return false;
  constexpr std::string_view tag = "OpenGL.ProgramBinary.v1";
  const auto* begin = static_cast<const char*>(key);
  return key != nullptr && std::search(begin, begin + size, tag.begin(), tag.end()) != begin + size;
}

size_t load_from_cache(void const* key, size_t keySize, void* value, size_t valueSize, void*) {
  if (skip_gl_program_binary(key, keySize)) return 0;
  std::lock_guard lock(cache_mutex);

  if (!cache_init()) {
    return 0;
  }

  sqlite::Transaction tx(db, Log);
  if (!tx) {
    Log.error("Failed to open load transaction");
    return 0;
  }

  const auto keyHash = XXH128(key, keySize, 0);
  check(sqlite3_bind_blob(load_stmt, 1, &keyHash, sizeof(keyHash), SQLITE_TRANSIENT));

  const auto ret = sqlite3_step(load_stmt);
  size_t foundSize;
  bool loadSucceeded = false;
  if (ret == SQLITE_ROW) {
    // Hit
    const auto foundPtr = sqlite3_column_blob(load_stmt, 0);
    foundSize = sqlite3_column_int64(load_stmt, 1);
    const bool compressed = sqlite3_column_int(load_stmt, 2) != 0;

    if (value && valueSize == foundSize) {
      loadSucceeded = true;
      if (compressed) {
#if defined(AURORA_CACHE_USE_ZSTD)
        const auto compSize = sqlite3_column_bytes(load_stmt, 0);
        const auto zstdRet = ZSTD_decompress(value, valueSize, foundPtr, compSize);
        if (ZSTD_isError(zstdRet)) {
          Log.error("zstd decompression error: {}", ZSTD_getErrorName(zstdRet));
          foundSize = 0;
          loadSucceeded = false;
        } else if (zstdRet != foundSize) {
          Log.error("zstd decompression size mismatch: expected {}, got {}", foundSize, zstdRet);
          foundSize = 0;
          loadSucceeded = false;
        }
#else
        Log.error("Cache entry is zstd-compressed but zstd support is disabled");
        foundSize = 0;
        loadSucceeded = false;
#endif
      } else {
        if (foundSize != 0 && !foundPtr) {
          Log.error("Cache entry is missing raw value data");
          foundSize = 0;
          loadSucceeded = false;
        } else if (foundSize != 0) {
          std::memcpy(value, foundPtr, foundSize);
        }
      }
    }
  } else if (ret == SQLITE_DONE) {
    // Miss
    foundSize = 0;
    stat_misses.fetch_add(1, std::memory_order_relaxed);
  } else {
    Log.error("Looking up cache key failed: {}", sqlite3_errmsg(db));
    return 0;
  }

  check(sqlite3_reset(load_stmt));
  tx.commit();

  if (loadSucceeded) {
    mark_used(keyHash);
    capture_row(key, keySize, value, foundSize);
    stat_hits.fetch_add(1, std::memory_order_relaxed);
  }

  return foundSize;
}

void store_to_cache(void const* key, size_t keySize, void const* value, size_t valueSize, void*) {
  if (skip_gl_program_binary(key, keySize)) return;
  std::lock_guard lock(cache_mutex);

  if (!cache_init()) {
    return;
  }

  sqlite::Transaction tx(db, Log, true);
  if (!tx) {
    Log.error("Failed to open store transaction");
    return;
  }

  const void* storedValue = value;
  sqlite3_uint64 storedValueSize = valueSize;
  int compressed = 0;
#if defined(AURORA_CACHE_USE_ZSTD)
  const auto bound = ZSTD_compressBound(valueSize);
  if (ZSTD_isError(bound)) {
    Log.error("Failed to calculate ZSTD_compressBound: {}", ZSTD_getErrorName(bound));
    return;
  }

  if (compress_buffer.size() < bound) {
    compress_buffer.resize(bound);
  }

  const auto compressRet = ZSTD_compress(compress_buffer.data(), compress_buffer.size(), value, valueSize, 0);
  if (ZSTD_isError(compressRet)) {
    Log.error("ZSTD compression error: {}", ZSTD_getErrorName(compressRet));
    return;
  }

  if (compressRet < valueSize) {
    storedValue = compress_buffer.data();
    storedValueSize = compressRet;
    compressed = 1;
  }
#endif

  const auto keyHash = XXH128(key, keySize, 0);
  check(sqlite3_bind_blob64(store_stmt, 1, &keyHash, sizeof(keyHash), SQLITE_TRANSIENT));
  check(
      sqlite3_bind_blob64(store_stmt, 2, storedValue, storedValueSize, compressed ? SQLITE_STATIC : SQLITE_TRANSIENT));
  check(sqlite3_bind_int64(store_stmt, 3, static_cast<sqlite3_int64>(valueSize)));
  check(sqlite3_bind_int(store_stmt, 4, compressed));

  const auto ret = sqlite3_step(store_stmt);
  if (ret != SQLITE_DONE) {
    // Error or something
    Log.error("Failed to insert row: {}", sqlite3_errmsg(db));
    return;
  }

  check(sqlite3_reset(store_stmt));
  check(sqlite3_bind_null(store_stmt, 2));
  check(sqlite3_bind_null(store_stmt, 4));

  tx.commit();
  mark_used(keyHash);
  capture_row(key, keySize, value, valueSize);
  if (!replaying) stat_stores.fetch_add(1, std::memory_order_relaxed);
}

// 2.0 GS B0: no prune here any more. Aurora calls this when its warm-up queue drains, which is before gecore, gscore and the GBA
// layers create their pipelines, so the 1.9 version deleted their rows every launch unless the game id started with "ULUS" (PSP) or a
// PS2 prefix. Rows are now pruned by age when the cache opens (open_session_and_prune), the same way for every game.
void cache_prune() {}

void cache_shutdown() {
#if defined(AURORA_CACHE_USE_ZSTD)
  compress_buffer.clear();
#endif
  cache_keys_marked.clear();
  if (use_stmt != nullptr) {
    check(sqlite3_finalize(use_stmt));
    use_stmt = nullptr;
  }
  if (load_stmt != nullptr) {
    check(sqlite3_finalize(load_stmt));
    load_stmt = nullptr;
  }
  if (store_stmt != nullptr) {
    check(sqlite3_finalize(store_stmt));
    store_stmt = nullptr;
  }
  if (db != nullptr) {
    check(sqlite3_close(db));
    db = nullptr;
  }
}

void cache_switch_dir(const char* dir) {
  std::lock_guard lock(cache_mutex);
  cache_shutdown();          // finalizes the statements and closes the database (it takes no lock itself)
  cache_broken = false;
  cache_dir_override = dir ? dir : "";
}

void cache_capture(bool on) {
  std::lock_guard lock(cache_mutex);
  capture_on = on;
}

void cache_capture_write() {
  std::vector<std::pair<std::vector<uint8_t>, std::vector<uint8_t>>> rows;
  bool was_on;
  { std::lock_guard lock(cache_mutex); rows = captured; was_on = capture_on; capture_on = false; replaying = true; }
  for (const auto& r : rows) store_to_cache(r.first.data(), r.first.size(), r.second.data(), r.second.size(), nullptr);
  { std::lock_guard lock(cache_mutex); capture_on = was_on; replaying = false; }
  Log.info("Dawn cache: {} shared rows written to {}", rows.size(), fs_path_to_string(cache_path()));
}

void cache_counts(uint64_t& hits, uint64_t& misses, uint64_t& stores) {
  hits = stat_hits.load(std::memory_order_relaxed);
  misses = stat_misses.load(std::memory_order_relaxed);
  stores = stat_stores.load(std::memory_order_relaxed);
}

} // namespace aurora::webgpu
