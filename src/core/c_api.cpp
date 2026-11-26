#include "bsd/bsd_core.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <curl/curl.h>

#include "bt_engine.hpp"
#include "core.hpp"
#include "download.hpp"
#include "log.hpp"
#include "thread_pool.hpp"
#include "utils.hpp"

namespace {

  thread_local std::string tls_last_error;

  void set_error(const std::string& message) { tls_last_error = message; }

  std::mutex g_init_mutex;
  int        g_init_refs  = 0;
  bool       g_curl_ready = false;

  bsd_log_fn g_log_callback = nullptr;
  void*      g_log_user     = nullptr;

  void log_thunk(int level, const char* message, void*) {
    if (g_log_callback) g_log_callback(g_log_user, level, message);
  }

  // A client built against an older header passes a smaller struct_size; the
  // fields it covers are read, the appended ones fall back to their default.
  // struct_size == 0 is the legacy spelling of "my struct is the newest one".
  bool covers(std::size_t given, std::size_t field_end) {
    return given == 0 || given >= field_end;
  }

#define BSD_COVERS(sz, type, member) \
  covers((sz), offsetof(type, member) + sizeof(type::member))

  bool valid_struct_size(std::size_t given, std::size_t minimum) {
    return given == 0 || given >= minimum;
  }

  // Smallest accepted struct_size: a header that predates the BitTorrent
  // fields still carries all HTTP fields, so the end of that prefix is the
  // floor. Anything below it is a caller bug.
  constexpr std::size_t kOptionsMinSize = offsetof(bsd_options, bt_listen_port);
  constexpr std::size_t kRequestMinSize = offsetof(bsd_request, protocol);

  // Cancellation is engine agnostic: bsd_handle_cancel() only needs
  // "something is running and it can be asked to stop".
  struct CancelTarget {
    virtual ~CancelTarget() = default;
    virtual void cancel() = 0;
  };

  template <typename T>
  struct CancelTargetOf final : CancelTarget {
    explicit CancelTargetOf(T& target) : target(target) {}
    void cancel() override { target.cancel(); }
    T& target;
  };

  bool is_magnet_url(const std::string& url) {
    static constexpr const char* kScheme = "magnet:";
    constexpr std::size_t scheme_len = 7;
    if (url.size() < scheme_len) return false;
    for (std::size_t i = 0; i < scheme_len; ++i) {
      if (std::tolower(static_cast<unsigned char>(url[i])) != kScheme[i]) {
        return false;
      }
    }
    return true;
  }

  // A local .torrent path: no scheme, an existing regular file, and the usual
  // extension. The extension check keeps a mistyped URL on the HTTP engine.
  bool is_torrent_file(const std::string& url) {
    if (url.empty() || is_magnet_url(url)) return false;
    if (url.find("://") != std::string::npos) return false;

    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path path = fs::u8path(url);
    if (!fs::is_regular_file(path, ec) || ec) return false;

    std::string ext = path.extension().string();
    for (char& c : ext) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return ext == ".torrent";
  }

} // namespace

struct bsd_handle {
  BSD_CORE::Options                     options;
  BSD_CORE::BtOptions                   bt_options;
  std::unique_ptr<BSD_CORE::ThreadPool> pool;

  std::mutex                            current_mutex;
  CancelTarget*                         current = nullptr;

  bool                                  init_held = false;
};

namespace {

  // Clears handle->current when bsd_download() leaves, on any path.
  struct CurrentGuard {
    bsd_handle*   handle;
    CancelTarget* target;
    ~CurrentGuard() {
      std::lock_guard<std::mutex> lock(handle->current_mutex);
      if (handle->current == target) handle->current = nullptr;
    }
  };

  int run_http(bsd_handle*        handle,
               const bsd_request* request,
               bsd_progress_fn    progress,
               void*              progress_user) {
    const std::string url(request->url);
    const std::string output =
      (request->output && *request->output) ? request->output : "DEFAULT";
    const std::string checksum =
      (request->checksum && *request->checksum) ? request->checksum : "NO_HASH_CHECK";

    bool was_cancelled = false;

    try {
      BSD_CORE::Downloader downloader(*handle->pool, handle->options, url,
                                      checksum, output);

      if (progress) {
        downloader.set_progress_callback(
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
          });
      }

      CancelTargetOf<BSD_CORE::Downloader> target{downloader};
      {
        std::lock_guard<std::mutex> lock(handle->current_mutex);
        handle->current = &target;
      }
      CurrentGuard guard{handle, &target};

      try {
        downloader.run();
      } catch (...) {
        was_cancelled = downloader.cancelled() && !downloader.aborted();
        throw;
      }

      return BSD_OK;

    } catch (const BSD_CORE::RetryableError& e) {
      if (was_cancelled) {
        set_error("cancelled");
        return BSD_ERROR_CANCELLED;
      }
      set_error(e.what());
      return BSD_ERROR_RETRYABLE;
    } catch (const BSD_CORE::DownloadError& e) {
      if (was_cancelled) {
        set_error("cancelled");
        return BSD_ERROR_CANCELLED;
      }
      set_error(e.what());
      return BSD_ERROR;
    } catch (const std::exception& e) {
      if (was_cancelled) {
        set_error("cancelled");
        return BSD_ERROR_CANCELLED;
      }
      set_error(e.what());
      return BSD_ERROR;
    } catch (...) {
      set_error("unknown error");
      return BSD_ERROR;
    }
  }

  int run_bt(bsd_handle*        handle,
             const bsd_request* request,
             bsd_progress_fn    progress,
             void*              progress_user,
             BSD_CORE::BtSourceKind kind) {
    if (bsd_has_magnet_support() == 0) {
      set_error("bsd_download: this build has no BitTorrent support "
                "(install libtorrent, then configure with "
                "-DVCPKG_MANIFEST_FEATURES=magnet)");
      return BSD_ERROR_UNSUPPORTED;
    }

    if (request->output && *request->output) {
      BSD_CORE::Log::warn()
        << "torrent: `output` is ignored, the torrent layout below the "
           "save path is kept";
    }
    if (request->checksum && *request->checksum) {
      BSD_CORE::Log::warn()
        << "torrent: `checksum` is ignored, BitTorrent verifies every "
           "piece itself";
    }

    bool was_cancelled = false;

    try {
      BSD_CORE::BtDownload download(
        handle->bt_options, kind, request->url,
        progress
          ? BSD_CORE::BtDownload::ProgressCallback(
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
          : BSD_CORE::BtDownload::ProgressCallback());

      CancelTargetOf<BSD_CORE::BtDownload> target{download};
      {
        std::lock_guard<std::mutex> lock(handle->current_mutex);
        handle->current = &target;
      }
      CurrentGuard guard{handle, &target};

      try {
        download.run();
      } catch (...) {
        was_cancelled = download.cancelled();
        throw;
      }

      return BSD_OK;

    } catch (const std::exception& e) {
      if (was_cancelled) {
        set_error("cancelled");
        return BSD_ERROR_CANCELLED;
      }
      set_error(e.what());
      return BSD_ERROR;
    } catch (...) {
      if (was_cancelled) {
        set_error("cancelled");
        return BSD_ERROR_CANCELLED;
      }
      set_error("unknown torrent error");
      return BSD_ERROR;
    }
  }

} // namespace

extern "C" {

const char* bsd_version(void) {
  static const std::string value = BSD_CORE::versionToString(
    BSD_CORE::version, BSD_CORE::build_version, BSD_CORE::is_beta);
  return value.c_str();
}

int bsd_has_magnet_support(void) {
#if BSD_HAVE_LIBTORRENT
  return 1;
#else
  return 0;
#endif
}

int bsd_init(void) {
  std::lock_guard<std::mutex> lock(g_init_mutex);
  if (!g_curl_ready) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
      return -1;
    }
    g_curl_ready = true;
  }
  ++g_init_refs;
  return 0;
}

void bsd_cleanup(void) {
  bool do_cleanup = false;
  {
    std::lock_guard<std::mutex> lock(g_init_mutex);
    if (g_init_refs > 0 && --g_init_refs == 0 && g_curl_ready) {
      g_curl_ready = false;
      do_cleanup   = true;
    }
  }
  if (do_cleanup) curl_global_cleanup();
}

bsd_handle* bsd_handle_create(const bsd_options* options) {
  if (!options) {
    set_error("bsd_handle_create: options is null");
    return nullptr;
  }
  if (!valid_struct_size(options->struct_size, kOptionsMinSize)) {
    set_error("bsd_handle_create: unsupported bsd_options.struct_size");
    return nullptr;
  }

  if (bsd_init() != 0) {
    set_error("bsd_handle_create: curl_global_init failed");
    return nullptr;
  }

  const std::size_t size = options->struct_size;

  auto handle = std::make_unique<bsd_handle>();
  handle->init_held = true;

  if (BSD_COVERS(size, bsd_options, dir) && options->dir) {
    handle->options.dir = options->dir;
  }

  if (BSD_COVERS(size, bsd_options, threads) && options->threads > 0) {
    handle->options.threads_num = static_cast<std::size_t>(
      std::clamp(options->threads, 1, 256));
  }

  if (BSD_COVERS(size, bsd_options, retry) && options->retry > 0) {
    handle->options.retry = options->retry;
  }
  if (BSD_COVERS(size, bsd_options, timeout_seconds) &&
      options->timeout_seconds > 0) {
    handle->options.timeout = options->timeout_seconds;
  }
  if (BSD_COVERS(size, bsd_options, continue_download)) {
    handle->options.continue_download = options->continue_download != 0;
  }
  if (BSD_COVERS(size, bsd_options, limit_rate_bytes_per_second)) {
    handle->options.limit_rate_bytes = options->limit_rate_bytes_per_second;
    handle->bt_options.limit_rate_bytes = options->limit_rate_bytes_per_second;
  }

  if (BSD_COVERS(size, bsd_options, proxy) && options->proxy) {
    handle->options.proxy = options->proxy;
  }
  if (BSD_COVERS(size, bsd_options, user_agent) && options->user_agent) {
    handle->options.user_agent = options->user_agent;
  }

  if (BSD_COVERS(size, bsd_options, header_count) &&
      BSD_COVERS(size, bsd_options, headers) &&
      options->headers && options->header_count > 0) {
    handle->options.headers.reserve(options->header_count);
    for (std::size_t i = 0; i < options->header_count; ++i) {
      if (options->headers[i]) {
        handle->options.headers.emplace_back(options->headers[i]);
      }
    }
  }

  // --- BitTorrent -------------------------------------------------------
  handle->bt_options.save_path = handle->options.dir;

  if (BSD_COVERS(size, bsd_options, bt_listen_port) &&
      options->bt_listen_port > 0) {
    handle->bt_options.listen_port = std::clamp(options->bt_listen_port, 1, 65535);
  }
  if (BSD_COVERS(size, bsd_options, bt_max_connections) &&
      options->bt_max_connections > 0) {
    handle->bt_options.max_connections =
      std::clamp(options->bt_max_connections, 8, 2000);
  }
  if (BSD_COVERS(size, bsd_options, bt_enable_dht)) {
    handle->bt_options.enable_dht = options->bt_enable_dht != 0;
  }
  if (BSD_COVERS(size, bsd_options, bt_metadata_timeout_seconds)) {
    const int timeout = options->bt_metadata_timeout_seconds;
    handle->bt_options.metadata_timeout_seconds = timeout > 0 ? timeout : 0;
  }
  if (BSD_COVERS(size, bsd_options, bt_save_path) && options->bt_save_path &&
      *options->bt_save_path) {
    handle->bt_options.save_path = options->bt_save_path;
  }

  try {
    handle->pool = std::make_unique<BSD_CORE::ThreadPool>(
      handle->options.threads_num);
  } catch (const std::exception& e) {
    set_error(e.what());
    bsd_cleanup();
    return nullptr;
  }

  return handle.release();
}

void bsd_handle_destroy(bsd_handle* handle) {
  if (!handle) return;

  // No download may be running at this point; the pool destructor joins the
  // worker threads and drains whatever is still queued.
  handle->pool.reset();

  const bool held = handle->init_held;
  delete handle;
  if (held) bsd_cleanup();
}

void bsd_handle_cancel(bsd_handle* handle) {
  if (!handle) return;
  std::lock_guard<std::mutex> lock(handle->current_mutex);
  if (handle->current) handle->current->cancel();
}

int bsd_download(bsd_handle*        handle,
                 const bsd_request* request,
                 bsd_progress_fn    progress,
                 void*              progress_user) {
  if (!handle || !handle->pool) {
    set_error("bsd_download: invalid handle");
    return BSD_ERROR_INVALID_ARG;
  }
  if (!request || !request->url) {
    set_error("bsd_download: request.url is required");
    return BSD_ERROR_INVALID_ARG;
  }
  if (!valid_struct_size(request->struct_size, kRequestMinSize)) {
    set_error("bsd_download: unsupported bsd_request.struct_size");
    return BSD_ERROR_INVALID_ARG;
  }

  int protocol = BSD_PROTOCOL_AUTO;
  if (BSD_COVERS(request->struct_size, bsd_request, protocol)) {
    protocol = request->protocol;
  }
  if (protocol != BSD_PROTOCOL_AUTO && protocol != BSD_PROTOCOL_HTTP &&
      protocol != BSD_PROTOCOL_MAGNET && protocol != BSD_PROTOCOL_TORRENT) {
    set_error("bsd_download: unknown request.protocol");
    return BSD_ERROR_INVALID_ARG;
  }

  const std::string url(request->url);
  if (protocol == BSD_PROTOCOL_MAGNET) {
    return run_bt(handle, request, progress, progress_user,
                  BSD_CORE::BtSourceKind::Magnet);
  }
  if (protocol == BSD_PROTOCOL_TORRENT) {
    return run_bt(handle, request, progress, progress_user,
                  BSD_CORE::BtSourceKind::TorrentFile);
  }
  if (protocol == BSD_PROTOCOL_AUTO) {
    if (is_magnet_url(url)) {
      return run_bt(handle, request, progress, progress_user,
                    BSD_CORE::BtSourceKind::Magnet);
    }
    if (is_torrent_file(url)) {
      return run_bt(handle, request, progress, progress_user,
                    BSD_CORE::BtSourceKind::TorrentFile);
    }
    return run_http(handle, request, progress, progress_user);
  }

  if (is_magnet_url(url)) {
    BSD_CORE::Log::warn()
      << "bsd_download: request.protocol forces HTTP but the url is a magnet "
         "link, the HTTP engine will most likely fail";
  }

  return run_http(handle, request, progress, progress_user);
}

const char* bsd_last_error(void) {
  return tls_last_error.c_str();
}

void bsd_set_log_silent(int silent) {
  BSD_CORE::Log::set_silent(silent != 0);
}

void bsd_set_log_console(int enabled) {
  BSD_CORE::Log::set_console(enabled != 0);
}

void bsd_set_log_level(int level) {
  const int clamped = std::clamp(level, 0, 5);
  BSD_CORE::Log::set_level(static_cast<BSD_CORE::LogLevel>(clamped));
}

void bsd_set_log_file(const char* path) {
  BSD_CORE::Log::set_file(path ? path : "");
}

void bsd_set_log_callback(bsd_log_fn callback, void* user) {
  g_log_callback = callback;
  g_log_user     = user;
  BSD_CORE::Log::set_callback(callback ? &log_thunk : nullptr, nullptr);
}

void bsd_log_message(int level, const char* message) {
  const int clamped = std::clamp(level, 0, 5);
  BSD_CORE::Log::Line line(static_cast<BSD_CORE::LogLevel>(clamped));
  line << (message ? message : "");
}

} // extern "C"
