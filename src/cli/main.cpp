#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "bsd/bsd_core.h"
#include "bsd/bsd_bt.h"
#include "option.hpp"

namespace {

  std::string join(const std::vector<std::string>& values, const char* sep = ", ") {
    std::ostringstream os;
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (i) os << sep;
      os << values[i];
    }
    return os.str();
  }

  std::string human_size(double bytes) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int i = 0;
    while (bytes >= 1024.0 && i < 4) { bytes /= 1024.0; ++i; }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f%s", bytes, units[i]);
    return buf;
  }

  std::string human_time(double sec) {
    if (sec <= 0 || sec > 99 * 3600) return "--:--";
    int s = static_cast<int>(sec);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
    return buf;
  }

  void log_line(int level, const std::string& message) {
    bsd_log_message(level, message.c_str());
  }

  // --- engine dispatch ------------------------------------------------------
  // The CLI owns the "which engine" decision: bsd_core only does HTTP/HTTPS,
  // bsd_bt only does BitTorrent. A magnet link or an existing local .torrent
  // file belongs to the BitTorrent engine, everything else to the HTTP one.

  bool starts_with_magnet(const std::string& url) {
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

  bool is_torrent_path(const std::string& url) {
    if (url.empty() || starts_with_magnet(url)) return false;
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

  bool is_bt_source(const std::string& url) {
    return starts_with_magnet(url) || is_torrent_path(url);
  }

  void dump_options(const BSD_CORE::Options& o) {
    log_line(BSD_LOG_DEBUG, "===== Options =====");
    log_line(BSD_LOG_DEBUG, "urls            = [" + join(o.urls) + "]");
    log_line(BSD_LOG_DEBUG, "output          = " + (o.outputs.empty() ? std::string("(auto)") : "[" + join(o.outputs) + "]"));
    log_line(BSD_LOG_DEBUG, "dir             = " + o.dir);
    log_line(BSD_LOG_DEBUG, "threads_num     = " + std::to_string(o.threads_num));
    log_line(BSD_LOG_DEBUG, "continue        = " + std::string(o.continue_download ? "true" : "false"));
    log_line(BSD_LOG_DEBUG, "limit_rate      = " + (o.limit_rate.empty() ? std::string("(none)") : o.limit_rate));
    log_line(BSD_LOG_DEBUG, "retry           = " + std::to_string(o.retry));
    log_line(BSD_LOG_DEBUG, "timeout         = " + std::to_string(o.timeout) + "s");
    log_line(BSD_LOG_DEBUG, "proxy           = " + (o.proxy.empty() ? std::string("(none)") : o.proxy));
    log_line(BSD_LOG_DEBUG, "headers         = [" + join(o.headers) + "]");
    log_line(BSD_LOG_DEBUG, "user_agent      = " + (o.user_agent.empty() ? std::string("(default)") : o.user_agent));
    log_line(BSD_LOG_DEBUG, "checksums       = " + (o.checksums.empty() ? std::string("(none)") : "[" + join(o.checksums) + "]"));
    log_line(BSD_LOG_DEBUG, "silent          = " + std::string(o.silent ? "true" : "false"));
    log_line(BSD_LOG_DEBUG, "log_file        = " + (o.log_file.empty() ? std::string("(console only)") : o.log_file));
    log_line(BSD_LOG_DEBUG, "bt_listen_port  = " + (o.bt_listen_port == 0 ? std::string("(random)") : std::to_string(o.bt_listen_port)));
    log_line(BSD_LOG_DEBUG, "bt_max_conns    = " + std::to_string(o.bt_max_connections));
    log_line(BSD_LOG_DEBUG, "bt_dht          = " + std::string(o.bt_enable_dht ? "true" : "false"));
    log_line(BSD_LOG_DEBUG, "bt_meta_timeout = " + (o.bt_metadata_timeout == 0 ? std::string("(forever)") : std::to_string(o.bt_metadata_timeout) + "s"));
    log_line(BSD_LOG_DEBUG, "bt_stall_timeout= " + (o.bt_stall_timeout == 0 ? std::string("(warn only)") : std::to_string(o.bt_stall_timeout) + "s"));
    log_line(BSD_LOG_DEBUG, "bt_save_path    = " + (o.bt_save_path.empty() ? std::string("(dir)") : o.bt_save_path));
    log_line(BSD_LOG_DEBUG, "bt_proxy        = " + (o.bt_proxy.empty() ? std::string("(direct)") : o.bt_proxy));
    log_line(BSD_LOG_DEBUG, "===================");
  }

  struct ProgressState {
    bool started  = false;
    bool finished = false;
  };

} // namespace

// extern "C" so the pointer type matches bsd_progress_fn / bsd_bt_progress_fn
// exactly (both callbacks share the same signature).
extern "C" void cli_progress_cb(void* user, uint64_t downloaded, uint64_t total,
                                double bytes_per_second, int finished) {
  auto* state = static_cast<ProgressState*>(user);
  state->started = true;

  // A magnet link only knows the payload size once its metadata arrived.
  if (!finished && total == 0) {
    std::fprintf(stderr, "\r fetching metadata...  %s/s            ",
                 human_size(bytes_per_second).c_str());
    std::fflush(stderr);
    return;
  }

  const double pct = total > 0
                   ? 100.0 * static_cast<double>(downloaded) / static_cast<double>(total)
                   : 0.0;
  const double eta = (bytes_per_second > 0 && total > downloaded)
                   ? static_cast<double>(total - downloaded) / bytes_per_second
                   : 0.0;

  std::fprintf(stderr, "\r%5.1f%%  %s / %s  %s/s  ETA %s   ",
               pct,
               human_size(static_cast<double>(downloaded)).c_str(),
               human_size(static_cast<double>(total)).c_str(),
               human_size(bytes_per_second).c_str(),
               human_time(eta).c_str());
  std::fflush(stderr);

  if (finished) {
    std::fprintf(stderr, "\n");
    state->finished = true;
  }
}

int main(int argc, char** argv) {
  std::srand(static_cast<unsigned>(std::time(nullptr)));

  std::optional<BSD_CORE::Options> parsed;

  try {
    parsed = BSD_CORE::parse_options(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "exception: %s\n", e.what());
    return 1;
  }

  if (!parsed) return 0;

  BSD_CORE::Options opts = std::move(*parsed);

  if (bsd_init() != 0) {
    std::fprintf(stderr, "failed to initialize bsd_core\n");
    return 1;
  }

  struct CoreCleanup {
    ~CoreCleanup() { bsd_cleanup(); }
  } core_cleanup;

  bsd_set_log_silent(opts.silent ? 1 : 0);
  if (!opts.log_file.empty()) {
    bsd_set_log_file(opts.log_file.c_str());
  }
  bsd_set_log_level(BSD_LOG_INFO);

#ifdef BSD_HAVE_BT
  bsd_bt_init();
  bsd_bt_set_log_silent(opts.silent ? 1 : 0);
  bsd_bt_set_log_level(BSD_BT_LOG_INFO);
  if (!opts.log_file.empty()) {
    bsd_bt_set_log_file(opts.log_file.c_str());
  }
#endif

  dump_options(opts);

  if (!opts.checksums.empty() && opts.checksums.size() != opts.urls.size()) {
    log_line(BSD_LOG_ERROR, "num of hash check list is not as same as url list, invaild hash check request");
    log_line(BSD_LOG_WARN, "clear the invaild check list");
    opts.checksums.clear();
  }

  if (!opts.outputs.empty() && opts.outputs.size() != opts.urls.size()) {
    log_line(BSD_LOG_ERROR, "num of hash output list is not as same as url list, invaild output request");
    log_line(BSD_LOG_WARN, "clear the invaild output list");
    opts.outputs.clear();
  }

  std::vector<const char*> header_ptrs;
  header_ptrs.reserve(opts.headers.size());
  for (const auto& header : opts.headers) header_ptrs.push_back(header.c_str());

  bsd_options core_options{};
  core_options.struct_size = sizeof(core_options);
  core_options.dir = opts.dir.c_str();
  core_options.threads = static_cast<int>(opts.threads_num);
  core_options.retry = opts.retry;
  core_options.timeout_seconds = opts.timeout;
  core_options.continue_download = opts.continue_download ? 1 : 0;
  core_options.limit_rate_bytes_per_second = opts.limit_rate_bytes;
  core_options.proxy = opts.proxy.empty() ? nullptr : opts.proxy.c_str();
  core_options.user_agent = opts.user_agent.empty() ? nullptr : opts.user_agent.c_str();
  core_options.headers = header_ptrs.empty() ? nullptr : header_ptrs.data();
  core_options.header_count = header_ptrs.size();

  bsd_handle* handle = bsd_handle_create(&core_options);
  if (!handle) {
    log_line(BSD_LOG_ERROR, std::string("failed to create download handle: ") + bsd_last_error());
    return 1;
  }

  bool bt_available = false;

#ifdef BSD_HAVE_BT
  bsd_bt_options bt_options{};
  bt_options.struct_size = sizeof(bt_options);
  bt_options.dir = opts.dir.c_str();
  bt_options.listen_port = opts.bt_listen_port;
  bt_options.max_connections = opts.bt_max_connections;
  bt_options.enable_dht = opts.bt_enable_dht ? 1 : 0;
  bt_options.metadata_timeout_seconds = opts.bt_metadata_timeout;
  bt_options.stall_timeout_seconds = opts.bt_stall_timeout;
  bt_options.bt_proxy = opts.bt_proxy.empty() ? nullptr : opts.bt_proxy.c_str();
  bt_options.save_path = opts.bt_save_path.empty() ? nullptr : opts.bt_save_path.c_str();
  bt_options.limit_rate_bytes_per_second = opts.limit_rate_bytes;

  bsd_bt_handle* bt_handle = bsd_bt_handle_create(&bt_options);
  if (bt_handle) {
    bt_available = true;
  } else {
    log_line(BSD_LOG_ERROR, std::string("failed to create BitTorrent handle: ") + bsd_bt_last_error());
  }
#endif

  std::size_t failed = 0;
  bool        unsupported = false;

  for (std::size_t i = 0; i < opts.urls.size(); ++i) {
    const std::string& url = opts.urls[i];

    const std::string checksum = opts.checksums.empty() ? std::string() : opts.checksums[i];
    const std::string output = opts.outputs.empty() ? std::string() : opts.outputs[i];

    bool ok = false;

    if (is_bt_source(url)) {
      if (!output.empty()) {
        log_line(BSD_LOG_WARN, "torrent: output is ignored, the torrent layout below the save path is kept");
      }
      if (!checksum.empty()) {
        log_line(BSD_LOG_WARN, "torrent: checksum is ignored, BitTorrent verifies every piece itself");
      }

#ifdef BSD_HAVE_BT
      if (!bt_available) {
        unsupported = true;
        log_line(BSD_LOG_ERROR, "this build has no BitTorrent engine (bsd_bt.dll): " + url);
      } else {
        bsd_bt_request bt_request{};
        bt_request.struct_size = sizeof(bt_request);
        bt_request.source = url.c_str();
        bt_request.source_kind = starts_with_magnet(url)
                               ? BSD_BT_SOURCE_MAGNET
                               : BSD_BT_SOURCE_TORRENT_FILE;

        ProgressState progress_state;
        const int rc = bsd_bt_download(bt_handle, &bt_request,
                                       opts.silent ? nullptr : &cli_progress_cb,
                                       &progress_state);

        if (progress_state.started && !progress_state.finished) {
          std::fputc('\n', stderr);
        }

        if (rc == BSD_BT_OK) {
          ok = true;
          log_line(BSD_LOG_INFO, "download finished: " + url);
        } else if (rc == BSD_BT_ERROR_CANCELLED) {
          log_line(BSD_LOG_WARN, "download cancelled: " + url);
        } else {
          log_line(BSD_LOG_ERROR,
                   "download failed (not retryable): " + url + " : " + bsd_bt_last_error());
        }
      }
#else
      unsupported = true;
      log_line(BSD_LOG_ERROR, "this build has no BitTorrent engine (bsd_bt.dll): " + url);
#endif
    } else {
      bsd_request request{};
      request.struct_size = sizeof(request);
      request.url = url.c_str();
      request.output = output.empty() ? nullptr : output.c_str();
      request.checksum = checksum.empty() ? nullptr : checksum.c_str();

      const int max_attempts = opts.retry;

      for (int attempt = 0; attempt < max_attempts + 1; ++attempt) {
        ProgressState progress_state;
        const int rc = bsd_download(handle, &request,
                                    opts.silent ? nullptr : &cli_progress_cb,
                                    &progress_state);

        if (progress_state.started && !progress_state.finished) {
          std::fputc('\n', stderr);
        }

        if (rc == BSD_OK) {
          ok = true;
          log_line(BSD_LOG_INFO, "download finished: " + url);
          break;
        }

        const std::string error = bsd_last_error();

        if (rc == BSD_ERROR_CANCELLED) {
          log_line(BSD_LOG_WARN, "download cancelled: " + url);
          break;
        }

        if (rc == BSD_ERROR_RETRYABLE) {
          log_line(BSD_LOG_WARN,
                   "attempt " + std::to_string(attempt + 1) + "/" +
                   std::to_string(max_attempts + 1) + " failed: " + error);

          if (attempt + 1 < max_attempts + 1) {
            auto backoff_ms = (1 << attempt) * 1000 + (std::rand() % 500);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
          }
          continue;
        }

        log_line(BSD_LOG_ERROR,
                 "download failed (not retryable): " + url + " : " + error);
        break;
      }
    }

    if (!ok) {
      ++failed;
      log_line(BSD_LOG_ERROR, "download gave up: " + url);
    }
  }

#ifdef BSD_HAVE_BT
  if (bt_handle) {
    bsd_bt_handle_destroy(bt_handle);
    bsd_bt_cleanup();
  }
#endif

  bsd_handle_destroy(handle);

  log_line(BSD_LOG_INFO, "all done");
  return failed == 0 ? 0 : (unsupported ? 5 : 1);
}
