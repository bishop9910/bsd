#include <optional>
#include <stdexcept>
#include <string>
#include <cstdint>

#include <CLI/CLI.hpp>
#include "bsd/bsd_core.h"
#ifdef BSD_HAVE_BT
#  include "bsd/bsd_bt.h"
#endif
#include "module_hash.hpp"
#include "option.hpp"
#include "version.hpp"

namespace {

  // `-v` names every file of the composition point. Beta builds also print the
  // SHA-256 of the file actually loaded, so a stale DLL next to bsd.exe cannot
  // pass as the build that was printed; releases print the plain version.
  std::string cli_version() {
    std::string v = std::to_string(BSD_CORE::version_major) + "." +
                    std::to_string(BSD_CORE::version_minor) + "." +
                    std::to_string(BSD_CORE::version_patch) + "+" +
                    std::to_string(BSD_CORE::build_version);
    if (BSD_CORE::is_beta) {
      v += "(beta)-[SHA256:" +
           BSD_CORE::module_sha256_or_unavailable(
               reinterpret_cast<const void*>(&cli_version)) +
           "]";
    }
    return v;
  }

  std::string padded_name(const char* name, std::size_t width) {
    std::string text(name);
    text.append(width > text.size() ? width - text.size() + 2 : 2, ' ');
    return text;
  }

  std::string version_text() {
    constexpr std::size_t kNameWidth = 12;   // "bsd_core.dll"
    std::string text = padded_name("bsd_core.dll", kNameWidth) + bsd_version();
    text += "\n" + padded_name("bsd_bt.dll", kNameWidth);
  #ifdef BSD_HAVE_BT
    text += bsd_bt_version();
  #else
    text += "(not linked into this bsd.exe)";
  #endif
    text += "\n" + padded_name("bsd.exe", kNameWidth) + cli_version();
    return text;
  }

  // Small, dependency free copy of the size parser: the CLI no longer links
  // the C++ internals of the core, only the exported C API.
  std::uint64_t parse_size(const std::string& s) {
    if (s.empty()) return 0;
    std::uint64_t mul = 1;
    std::string num = s;
    char suffix = s.back();
    if (suffix == 'K' || suffix == 'k') { mul = 1024ULL;                 num.pop_back(); }
    else if (suffix == 'M' || suffix == 'm') { mul = 1024ULL * 1024;     num.pop_back(); }
    else if (suffix == 'G' || suffix == 'g') { mul = 1024ULL * 1024 * 1024; num.pop_back(); }

    try {
      std::size_t pos = 0;
      std::uint64_t v = std::stoull(num, &pos);
      if (pos != num.size()) throw std::invalid_argument("trailing");
      return v * mul;
    } catch (...) {
      throw std::runtime_error("invalid size: " + s);
    }
  }

} // namespace

namespace BSD_CORE {

  std::optional<Options> parse_options(int argc, char** argv) {
   CLI::App app{"BSD bishop9910 downloader - a multi-thread downloader"};

   app.set_version_flag("-v,--version", version_text());

   Options opts;

   // ---- URL参数 ----
   app.add_option("url", opts.urls,
                  "Download URL(multiple): http(s)://, magnet:?xt=... or a local .torrent file")
      ->required()
      ->expected(-1);   // 收 1 到 N 个

   // ---- 基础 ----
   app.add_option("-o,--output", opts.outputs, "Output file name(multiple)");
   app.add_option("-d,--dir",    opts.dir,    "Download directory")
      ->default_val(".");
   app.add_option("-t,--threads", opts.threads_num, "Number of concurrent threads")
      ->default_val(16)
      ->check(CLI::Range(1, 256));

   // ---- 行为 ----
   app.add_flag("-c,--continue", opts.continue_download, "Resume download");
   app.add_option("--limit-rate", opts.limit_rate, "Total rate limit for all threads, e.g. 1M")
      ->default_val("1G");
   app.add_option("--retry",   opts.retry,   "Number of retries")
      ->default_val(3);
   app.add_option("--timeout", opts.timeout, "Timeout in seconds")
      ->default_val(90);

   // ---- 网络 ----
   app.add_option("--proxy",      opts.proxy,      "Proxy URL");
   app.add_option("-H,--header",  opts.headers,    "Custom header, can be repeated")
      ->take_all(); // 全要
   app.add_option("--user-agent", opts.user_agent, "User-Agent");
   app.add_option("--checksum",   opts.checksums,   "Checksum, format type:hash(multiple)");

   // ---- BitTorrent ----
   bool no_dht = false;
   app.add_option("--bt-listen-port", opts.bt_listen_port,
                  "BitTorrent listen port, 0 = pick a free one")
      ->default_val(0)
      ->check(CLI::Range(0, 65535));
   app.add_option("--bt-max-connections", opts.bt_max_connections,
                  "BitTorrent max peer connections")
      ->default_val(200)
      ->check(CLI::Range(8, 2000));
   app.add_flag("--no-bt-dht", no_dht, "Disable DHT for magnet links (trackers only)");
   app.add_option("--bt-metadata-timeout", opts.bt_metadata_timeout,
                  "Give up after N seconds without magnet metadata, 0 = wait forever")
      ->default_val(0);
   app.add_option("--bt-stall-timeout", opts.bt_stall_timeout,
                  "Give up after N seconds with no progress and no connected peer, 0 = warn only")
      ->default_val(0);
   app.add_option("--bt-save-path", opts.bt_save_path,
                  "Save path for torrents, defaults to --dir");
   app.add_option("--bt-proxy", opts.bt_proxy,
                  "Proxy for trackers and peers, e.g. socks5://127.0.0.1:7890 "
                  "or http://127.0.0.1:8080 (user:pass@ works too)");

   // ---- 日志 ----
   app.add_flag("-s,--silent",      opts.silent,   "Silent mode, no output");
   app.add_option("--log-file",     opts.log_file, "Write log to file");

   try {
      app.parse(argc, argv);
      opts.limit_rate_bytes = parse_size(opts.limit_rate);
      opts.bt_enable_dht = !no_dht;
   } catch (const CLI::ParseError& e) {
      app.exit(e);
      return std::nullopt;
   }catch(const std::exception& e){
      const std::string message = std::string("exception: ") + e.what();
      bsd_log_message(BSD_LOG_ERROR, message.c_str());
      return std::nullopt;
   }

   return opts;
  }

} // namespace BSD_CORE
