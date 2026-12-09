#include "bsd/bsd_bt.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#include <libtorrent/version.hpp>

#include "bt_engine.hpp"
#include "log.hpp"
#include "module_hash.hpp"
#include "version.hpp"

namespace {

  thread_local std::string tls_last_error;

  void set_error(const std::string& message) { tls_last_error = message; }

  std::mutex g_init_mutex;
  int        g_init_refs = 0;

  bsd_bt_log_fn g_log_callback = nullptr;
  void*         g_log_user     = nullptr;

  void log_thunk(int level, const char* message, void*) {
    if (g_log_callback) g_log_callback(g_log_user, level, message);
  }

  // Same struct_size contract as bsd_core.h: read a field only when the
  // caller's struct_size covers it, so appended fields stay ABI compatible.
  bool covers(std::size_t given, std::size_t field_end) {
    return given == 0 || given >= field_end;
  }

#define BSD_COVERS(sz, type, member) \
  covers((sz), offsetof(type, member) + sizeof(type::member))

  bool valid_struct_size(std::size_t given, std::size_t minimum) {
    return given == 0 || given >= minimum;
  }

  // Version 1 floor of both structs; later fields may be appended above it.
  constexpr std::size_t kOptionsMinSize =
    offsetof(bsd_bt_options, limit_rate_bytes_per_second) +
    sizeof(std::uint64_t);
  constexpr std::size_t kRequestMinSize =
    offsetof(bsd_bt_request, source_kind) + sizeof(int);

  bool starts_with_magnet(const std::string& value) {
    static constexpr const char* kScheme = "magnet:";
    constexpr std::size_t scheme_len = 7;
    if (value.size() < scheme_len) return false;
    for (std::size_t i = 0; i < scheme_len; ++i) {
      if (std::tolower(static_cast<unsigned char>(value[i])) != kScheme[i]) {
        return false;
      }
    }
    return true;
  }

} // namespace

struct bsd_bt_handle {
  BSD_BT::Options       options;
  std::mutex            current_mutex;
  BSD_BT::TorrentDownload* current = nullptr;
  bool                  init_held = false;
};

namespace {

  // Clears handle->current when bsd_bt_download() leaves, on any path.
  struct CurrentGuard {
    bsd_bt_handle*           handle;
    BSD_BT::TorrentDownload* target;
    ~CurrentGuard() {
      std::lock_guard<std::mutex> lock(handle->current_mutex);
      if (handle->current == target) handle->current = nullptr;
    }
  };

} // namespace

extern "C" {

const char* bsd_bt_version(void) {
  static const std::string value = [] {
    std::string v = std::to_string(BSD_CORE::version_major) + "." +
                    std::to_string(BSD_CORE::version_minor) + "." +
                    std::to_string(BSD_CORE::version_patch) + "+" +
                    std::to_string(BSD_CORE::build_version);
    if (BSD_CORE::is_beta) v += "(beta)";
    v += std::string("-[libtorrent:") + LIBTORRENT_VERSION + "]";
    if (BSD_CORE::is_beta) {
      // Fingerprint of bsd_bt.dll itself, next to the libtorrent version it was
      // built against. Beta builds only.
      v += std::string("-[SHA256:") +
           BSD_CORE::module_sha256_or_unavailable(
               reinterpret_cast<const void*>(&bsd_bt_version)) +
           "]";
    }
    return v;
  }();
  return value.c_str();
}

int bsd_bt_init(void) {
  std::lock_guard<std::mutex> lock(g_init_mutex);
  ++g_init_refs;
  return 0;
}

void bsd_bt_cleanup(void) {
  std::lock_guard<std::mutex> lock(g_init_mutex);
  if (g_init_refs > 0) --g_init_refs;
}

bsd_bt_handle* bsd_bt_handle_create(const bsd_bt_options* options) {
  if (!options) {
    set_error("bsd_bt_handle_create: options is null");
    return nullptr;
  }
  if (!valid_struct_size(options->struct_size, kOptionsMinSize)) {
    set_error("bsd_bt_handle_create: unsupported bsd_bt_options.struct_size");
    return nullptr;
  }

  bsd_bt_init();

  const std::size_t size = options->struct_size;

  auto handle = std::make_unique<bsd_bt_handle>();
  handle->init_held = true;

  handle->options.save_path = ".";
  if (BSD_COVERS(size, bsd_bt_options, dir) && options->dir) {
    handle->options.save_path = options->dir;
  }
  if (BSD_COVERS(size, bsd_bt_options, listen_port) &&
      options->listen_port > 0) {
    handle->options.listen_port =
      std::clamp(options->listen_port, 1, 65535);
  }
  if (BSD_COVERS(size, bsd_bt_options, max_connections) &&
      options->max_connections > 0) {
    handle->options.max_connections =
      std::clamp(options->max_connections, 8, 2000);
  }
  if (BSD_COVERS(size, bsd_bt_options, enable_dht)) {
    handle->options.enable_dht = options->enable_dht != 0;
  }
  if (BSD_COVERS(size, bsd_bt_options, metadata_timeout_seconds)) {
    const int timeout = options->metadata_timeout_seconds;
    handle->options.metadata_timeout_seconds = timeout > 0 ? timeout : 0;
  }
  if (BSD_COVERS(size, bsd_bt_options, save_path) && options->save_path &&
      *options->save_path) {
    handle->options.save_path = options->save_path;
  }
  if (BSD_COVERS(size, bsd_bt_options, limit_rate_bytes_per_second)) {
    handle->options.limit_rate_bytes =
      options->limit_rate_bytes_per_second;
  }
  if (BSD_COVERS(size, bsd_bt_options, stall_timeout_seconds)) {
    const int timeout = options->stall_timeout_seconds;
    handle->options.stall_timeout_seconds = timeout > 0 ? timeout : 0;
  }
  if (BSD_COVERS(size, bsd_bt_options, bt_proxy) && options->bt_proxy &&
      *options->bt_proxy) {
    handle->options.proxy = options->bt_proxy;
  }

  return handle.release();
}

void bsd_bt_handle_destroy(bsd_bt_handle* handle) {
  if (!handle) return;

  // No download may be running at this point.
  const bool held = handle->init_held;
  delete handle;
  if (held) bsd_bt_cleanup();
}

void bsd_bt_handle_cancel(bsd_bt_handle* handle) {
  if (!handle) return;
  std::lock_guard<std::mutex> lock(handle->current_mutex);
  if (handle->current) handle->current->cancel();
}

int bsd_bt_download(bsd_bt_handle*        handle,
                    const bsd_bt_request* request,
                    bsd_bt_progress_fn    progress,
                    void*                 progress_user) {
  if (!handle) {
    set_error("bsd_bt_download: invalid handle");
    return BSD_BT_ERROR_INVALID_ARG;
  }
  if (!request || !request->source) {
    set_error("bsd_bt_download: request.source is required");
    return BSD_BT_ERROR_INVALID_ARG;
  }
  if (!valid_struct_size(request->struct_size, kRequestMinSize)) {
    set_error("bsd_bt_download: unsupported bsd_bt_request.struct_size");
    return BSD_BT_ERROR_INVALID_ARG;
  }

  int source_kind = BSD_BT_SOURCE_AUTO;
  if (BSD_COVERS(request->struct_size, bsd_bt_request, source_kind)) {
    source_kind = request->source_kind;
  }
  if (source_kind != BSD_BT_SOURCE_AUTO &&
      source_kind != BSD_BT_SOURCE_MAGNET &&
      source_kind != BSD_BT_SOURCE_TORRENT_FILE) {
    set_error("bsd_bt_download: unknown request.source_kind");
    return BSD_BT_ERROR_INVALID_ARG;
  }

  const std::string source(request->source);
  const bool       magnet = source_kind == BSD_BT_SOURCE_MAGNET ||
                            (source_kind == BSD_BT_SOURCE_AUTO &&
                             starts_with_magnet(source));
  const BSD_BT::SourceKind engine_kind =
    magnet ? BSD_BT::SourceKind::Magnet : BSD_BT::SourceKind::TorrentFile;

  bool was_cancelled = false;

  try {
    BSD_BT::TorrentDownload download(
      handle->options, engine_kind, source,
      progress
        ? BSD_BT::TorrentDownload::ProgressCallback(
            [progress, progress_user](std::uint64_t downloaded,
                                      std::uint64_t total,
                                      double bytes_per_second,
                                      bool finished) {
              try {
                progress(progress_user, downloaded, total, bytes_per_second,
                         finished ? 1 : 0);
              } catch (...) {
                // never let client code unwind through the C boundary
              }
            })
        : BSD_BT::TorrentDownload::ProgressCallback());

    {
      std::lock_guard<std::mutex> lock(handle->current_mutex);
      handle->current = &download;
    }
    CurrentGuard guard{handle, &download};

    try {
      download.run();
    } catch (...) {
      was_cancelled = download.cancelled();
      throw;
    }

    return BSD_BT_OK;

  } catch (const std::exception& e) {
    if (was_cancelled) {
      set_error("cancelled");
      return BSD_BT_ERROR_CANCELLED;
    }
    set_error(e.what());
    return BSD_BT_ERROR;
  } catch (...) {
    if (was_cancelled) {
      set_error("cancelled");
      return BSD_BT_ERROR_CANCELLED;
    }
    set_error("unknown torrent error");
    return BSD_BT_ERROR;
  }
}

const char* bsd_bt_last_error(void) {
  return tls_last_error.c_str();
}

void bsd_bt_set_log_silent(int silent) {
  BSD_CORE::Log::set_silent(silent != 0);
}

void bsd_bt_set_log_console(int enabled) {
  BSD_CORE::Log::set_console(enabled != 0);
}

void bsd_bt_set_log_level(int level) {
  const int clamped = std::clamp(level, 0, 5);
  BSD_CORE::Log::set_level(static_cast<BSD_CORE::LogLevel>(clamped));
}

void bsd_bt_set_log_file(const char* path) {
  BSD_CORE::Log::set_file(path ? path : "");
}

void bsd_bt_set_log_callback(bsd_bt_log_fn callback, void* user) {
  g_log_callback = callback;
  g_log_user     = user;
  BSD_CORE::Log::set_callback(callback ? &log_thunk : nullptr, nullptr);
}

} // extern "C"
