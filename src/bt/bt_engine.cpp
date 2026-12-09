#include "bt_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <libtorrent/alert_types.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/version.hpp>

#include "log.hpp"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")
#else
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace BSD_BT {

  namespace {

    constexpr auto kPollInterval     = std::chrono::milliseconds(200);
    constexpr auto kProgressInterval = std::chrono::milliseconds(500);

    // How often the diagnostic "bt status:" line is written (peers/seeds/rate).
    constexpr auto kStatusLogInterval = std::chrono::seconds(60);

    // Warn once when a torrent has made no progress for this long while it has
    // no peer connected. Not exposed: the user-facing knob is the opt-in
    // stall_timeout_seconds.
    constexpr int kStallWarnSeconds = 60;

    // A torrent that was just added has no peers yet and that is normal:
    // libtorrent announces every 15-30 minutes. The stall clock therefore only
    // starts once the torrent proved it could reach the swarm (a tracker
    // replied, or a peer/progress showed up), and this delay is the fallback
    // for tracker-less (DHT only) torrents that never get an announce reply.
    // Not covered by the local tests: verifying it needs a 5+ minute run.
    constexpr auto kStallArmDelay = std::chrono::minutes(5);

    // Metadata phase: while a magnet's .torrent is still being fetched nothing
    // else can be logged, so "every tracker timed out" looked exactly like a
    // silent hang. Warn after this delay, then repeat every interval. Not
    // fatal: metadata_timeout_seconds stays the only bound, and it is opt-in.
    constexpr auto kMetadataWarnDelay    = std::chrono::seconds(60);
    constexpr auto kMetadataWarnInterval = std::chrono::minutes(5);

    // IPv6 probe target: keep it here, not inside the probe, so swapping the
    // endpoint is a one-line change. Any stable TCP/443 anycast address works;
    // this one is a Cloudflare resolver.
    constexpr const char* kIpv6ProbeHost = "2606:4700:4700::1111";
    constexpr unsigned short kIpv6ProbePort = 443;

    // Binding [::] on a host without a routable IPv6 address makes libtorrent
    // announce over IPv6 sockets that cannot reach anything: every tracker
    // then reports "skipping tracker announce (unreachable)" and the noise
    // buries the real observation data.
    //
    // Adapter enumeration is NOT a substitute: Teredo / ISATAP / ULA
    // addresses prove nothing about routing, and this machine has all of them,
    // so GetAdaptersAddresses reports "IPv6 present" while every announce
    // still fails. A UDP connect() is equally useless (the route entry exists,
    // packets do not leave). Hence the TCP probe below: only bind [::] when a
    // global IPv6 endpoint actually answers. The false-negative case (IPv6
    // works but this particular endpoint is blocked) degrades to IPv4-only,
    // which is the safe side.
    //
    // Cost: one TCP connect with a 500ms cap, and it runs once per process
    // (see kIpv6Available at the call site), not once per download.
    bool has_usable_ipv6() {
#ifdef _WIN32
      WSADATA wsa{};
      ::WSAStartup(MAKEWORD(2, 2), &wsa);

      const SOCKET fd = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
      if (fd == INVALID_SOCKET) return false;
#else
      const int fd = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
      if (fd < 0) return false;
#endif

      u_long nonblocking = 1;
#ifdef _WIN32
      ::ioctlsocket(fd, FIONBIO, &nonblocking);
#else
      ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
#endif

      sockaddr_in6 target{};
      target.sin6_family = AF_INET6;
      target.sin6_port = htons(kIpv6ProbePort);

      bool ok = false;
      if (::inet_pton(AF_INET6, kIpv6ProbeHost, &target.sin6_addr) == 1) {
        ::connect(fd, reinterpret_cast<sockaddr*>(&target), sizeof(target));

        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(fd, &write_set);
        timeval timeout{};
        timeout.tv_usec = 500 * 1000;

        if (::select(static_cast<int>(fd) + 1, nullptr, &write_set, nullptr,
                     &timeout) > 0) {
          int error = 0;
          int length = sizeof(error);
          ::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error),
                       &length);
          ok = (error == 0);
        }
      }

#ifdef _WIN32
      ::closesocket(fd);
#else
      ::close(fd);
#endif
      return ok;
    }

    void report(const TorrentDownload::ProgressCallback& progress,
                std::uint64_t done, std::uint64_t total, double rate,
                bool finished) {
      if (!progress) return;
      try {
        progress(done, total, rate, finished);
      } catch (...) {
        // A misbehaving client callback must not kill the download.
      }
    }

    // libtorrent fills error messages with OS-localized text, which turns into
    // mojibake in a zh-CN console. Log the numeric code (always) and keep the
    // message only when it is plain ASCII, instead of converting encodings at
    // the logging layer.
    bool is_plain_ascii(const std::string& text) {
      for (unsigned char c : text) {
        if (c < 0x20 || c > 0x7e) return false;
      }
      return true;
    }

    std::string describe_error(lt::error_code const& ec) {
      std::string text = "code " + std::to_string(ec.value());
      const std::string category = ec.category().name();
      if (!category.empty()) text += " (" + category + ")";
      const std::string message = ec.message();
      if (!message.empty() && is_plain_ascii(message)) text += ": " + message;
      return text;
    }

    std::string visible_text(const std::string& text) {
      return is_plain_ascii(text) ? text : std::string("(non-ASCII message withheld)");
    }

    std::uint64_t to_bytes(std::int64_t value) {
      return value > 0 ? static_cast<std::uint64_t>(value) : 0;
    }

    // "socks5://host:port", "socks5://user:pass@host:port", "socks4://..." or
    // "http://...". Credentials switch SOCKS5/HTTP to the *_pw variants
    // libtorrent requires. Malformed input throws instead of falling back to a
    // direct connection: silently ignoring a proxy is how you end up debugging
    // "the tracker is unreachable" for an hour.
    struct ProxySpec {
      int         type = 0;   // lt::settings_pack::proxy_type_t
      std::string scheme;
      std::string host;
      int         port = 0;
      std::string user;
      std::string password;
    };

    ProxySpec parse_proxy(const std::string& text) {
      const auto scheme_end = text.find("://");
      if (scheme_end == std::string::npos) {
        throw std::runtime_error("invalid proxy `" + text +
                                 "`: expected scheme://host:port");
      }

      ProxySpec spec;
      spec.scheme = text.substr(0, scheme_end);
      if (spec.scheme == "socks5") {
        spec.type = lt::settings_pack::socks5;
      } else if (spec.scheme == "socks4") {
        spec.type = lt::settings_pack::socks4;
      } else if (spec.scheme == "http") {
        spec.type = lt::settings_pack::http;
      } else {
        throw std::runtime_error("invalid proxy `" + text + "`: unknown scheme `" +
                                 spec.scheme +
                                 "` (use socks5://, socks4:// or http://)");
      }

      std::string rest = text.substr(scheme_end + 3);
      const auto at = rest.rfind('@');
      if (at != std::string::npos) {
        const std::string credentials = rest.substr(0, at);
        rest = rest.substr(at + 1);
        const auto colon = credentials.find(':');
        spec.user = credentials.substr(0, colon);
        if (colon != std::string::npos) {
          spec.password = credentials.substr(colon + 1);
        }
        if (spec.type == lt::settings_pack::socks5) {
          spec.type = lt::settings_pack::socks5_pw;
        } else if (spec.type == lt::settings_pack::http) {
          spec.type = lt::settings_pack::http_pw;
        }
      }

      const auto colon = rest.rfind(':');
      if (colon == std::string::npos || colon == 0) {
        throw std::runtime_error("invalid proxy `" + text +
                                 "`: expected scheme://host:port");
      }
      spec.host = rest.substr(0, colon);
      const std::string port_text = rest.substr(colon + 1);
      if (port_text.empty() || port_text.size() > 5 ||
          port_text.find_first_not_of("0123456789") != std::string::npos) {
        throw std::runtime_error("invalid proxy `" + text + "`: bad port `" +
                                 port_text + "`");
      }
      const int port = std::stoi(port_text);
      if (port < 1 || port > 65535) {
        throw std::runtime_error("invalid proxy `" + text +
                                 "`: port must be 1..65535");
      }
      spec.port = port;
      return spec;
    }

  } // namespace

  struct TorrentDownload::Impl {
    Impl(const Options& options, SourceKind kind, const std::string& source)
      : timeout_seconds_(options.metadata_timeout_seconds),
        stall_timeout_seconds_(options.stall_timeout_seconds) {

      lt::settings_pack sp;

      // 2.x has a set_int overload taking the category flags directly; the
      // implicit conversion to int is gone under ABI version 2.
      //
      // tracker is in the mask on purpose: tracker_error_alert and
      // url_seed_alert already arrive via error, but tracker_reply_alert and
      // tracker_warning_alert only arrive via tracker and carry the announce
      // interval used for rate-limit observation.
#if LIBTORRENT_VERSION_NUM >= 20000
      sp.set_int(lt::settings_pack::alert_mask,
                 lt::alert_category::error | lt::alert_category::status |
                     lt::alert_category::tracker);
#else
      sp.set_int(lt::settings_pack::alert_mask,
                 static_cast<int>(lt::alert::error_notification |
                                  lt::alert::status_notification |
                                  lt::alert::tracker_notification));
#endif
      sp.set_bool(lt::settings_pack::enable_dht, options.enable_dht);
      sp.set_int(lt::settings_pack::connections_limit,
                 std::clamp(options.max_connections, 8, 2000));

      const std::string port =
        std::to_string(std::clamp(options.listen_port, 0, 65535));

      // A proxy replaces the listen sockets: libtorrent keeps a single
      // proxy-facing interface and accepts no inbound connections, so the
      // settings below would be overridden anyway.
      const bool proxied = !options.proxy.empty();
      ProxySpec proxy{};
      if (proxied) {
        proxy = parse_proxy(options.proxy);
        sp.set_int(lt::settings_pack::proxy_type, proxy.type);
        sp.set_str(lt::settings_pack::proxy_hostname, proxy.host);
        // proxy_port is an int setting; setting it as a string is silently
        // dropped and the session then dials port 0, which surfaces as
        // WSAEADDRNOTAVAIL (10049) before any connection is attempted.
        sp.set_int(lt::settings_pack::proxy_port, proxy.port);
        if (!proxy.user.empty()) {
          sp.set_str(lt::settings_pack::proxy_username, proxy.user);
        }
        if (!proxy.password.empty()) {
          sp.set_str(lt::settings_pack::proxy_password, proxy.password);
        }
        sp.set_bool(lt::settings_pack::proxy_tracker_connections, true);
        sp.set_bool(lt::settings_pack::proxy_peer_connections, true);
        // Resolve hostnames through the proxy; otherwise the local resolver
        // hands back a fake-IP placeholder that nothing can route to.
        sp.set_bool(lt::settings_pack::proxy_hostnames, true);
        BSD_CORE::Log::info() << "bt proxy: " << proxy.scheme << "://" << proxy.host
                              << ":" << proxy.port
                              << " (trackers and peers, no inbound connections)";
      }

      // Once per process: a 500ms probe before every download would tax every
      // task on IPv4-only hosts. Consequence: a VPN / network switch after
      // startup is not re-detected; restart the process in that case.
      static const bool kIpv6Available = has_usable_ipv6();

      if (!proxied) {
        const bool ipv6 = kIpv6Available;

        // Deliberately no source-address binding. Pinning listen/outgoing to
        // the IPv4 default-route address used to silence the per-adapter
        // announces (VPN and host-only adapters produced tracker errors), but
        // it breaks on hosts behind a fake-IP proxy: the tracker hostname
        // resolves to a synthetic address that is only reachable through the
        // system route, so a pinned source makes libtorrent report
        // announce_skipped (180) for every tracker and peer discovery silently
        // degrades to DHT only. Letting the session pick its own source keeps
        // the proxy path working; the extra per-adapter announces only cost
        // log noise.
        std::string interfaces = "0.0.0.0:" + port;
        if (ipv6) interfaces += ",[::]:" + port;
        sp.set_str(lt::settings_pack::listen_interfaces, interfaces);
        BSD_CORE::Log::info() << "bt listen interfaces: " << interfaces
                              << " (ipv6 " << (ipv6 ? "available" : "disabled")
                              << ")";
      }

      if (options.limit_rate_bytes > 0) {
        const std::uint64_t limit =
          std::min<std::uint64_t>(options.limit_rate_bytes, 0x7fffffffULL);
        sp.set_int(lt::settings_pack::download_rate_limit,
                   static_cast<int>(limit));
      }

      session_.apply_settings(sp);

      // Read back what the session accepted. apply_settings() silently drops a
      // value whose type doesn't match the setting key: the proxy port used to
      // be written as a string, kept its default of 0, and every tracker dial
      // failed with WSAEADDRNOTAVAIL (10049) before the proxy was contacted.
      // Verify the settings that decide behaviour instead of trusting the call.
      {
        const lt::settings_pack applied = session_.get_settings();
        std::string mismatch;
        const auto note = [&mismatch](const char* name, const std::string& got,
                                      const std::string& want) {
          if (!mismatch.empty()) mismatch += "; ";
          mismatch += std::string(name) + "=" + got + " (wanted " + want + ")";
        };
        const auto check_int = [&](int key, int want, const char* name) {
          const int got = applied.get_int(key);
          if (got != want) note(name, std::to_string(got), std::to_string(want));
        };
        const auto check_bool = [&](int key, bool want, const char* name) {
          const bool got = applied.get_bool(key);
          if (got != want) note(name, got ? "1" : "0", want ? "1" : "0");
        };
        const auto check_str = [&](int key, const std::string& want, const char* name) {
          const std::string got = applied.get_str(key);
          if (got != want) note(name, "`" + got + "`", "`" + want + "`");
        };

        check_bool(lt::settings_pack::enable_dht, options.enable_dht, "enable_dht");
        check_int(lt::settings_pack::connections_limit,
                  std::clamp(options.max_connections, 8, 2000), "connections_limit");
#if LIBTORRENT_VERSION_NUM >= 20000
        check_int(lt::settings_pack::alert_mask,
                  static_cast<int>(static_cast<std::uint32_t>(
                    lt::alert_category::error | lt::alert_category::status |
                    lt::alert_category::tracker)),
                  "alert_mask");
#endif
        if (options.limit_rate_bytes > 0) {
          check_int(lt::settings_pack::download_rate_limit,
                    static_cast<int>(
                      std::min<std::uint64_t>(options.limit_rate_bytes, 0x7fffffffULL)),
                    "download_rate_limit");
        }
        if (proxied) {
          check_int(lt::settings_pack::proxy_type, proxy.type, "proxy_type");
          check_str(lt::settings_pack::proxy_hostname, proxy.host, "proxy_hostname");
          check_int(lt::settings_pack::proxy_port, proxy.port, "proxy_port");
          check_bool(lt::settings_pack::proxy_tracker_connections, true,
                     "proxy_tracker_connections");
          check_bool(lt::settings_pack::proxy_peer_connections, true,
                     "proxy_peer_connections");
          check_bool(lt::settings_pack::proxy_hostnames, true, "proxy_hostnames");
          if (!proxy.user.empty()) {
            check_str(lt::settings_pack::proxy_username, proxy.user, "proxy_username");
          }
          if (!proxy.password.empty()) {
            check_str(lt::settings_pack::proxy_password, proxy.password, "proxy_password");
          }
        }
        if (!mismatch.empty()) {
          throw std::runtime_error("bt settings rejected by libtorrent: " + mismatch);
        }
      }

      lt::error_code ec;
      lt::add_torrent_params params;
      if (kind == SourceKind::TorrentFile) {
        params = lt::load_torrent_file(source, ec, lt::load_torrent_limits{});
        if (ec) {
          throw std::runtime_error("cannot read torrent file `" + source +
                                   "`: " + ec.message());
        }
        BSD_CORE::Log::info() << "load torrent file: " << source;
      } else {
        params = lt::parse_magnet_uri(source, ec);
        if (ec) {
          throw std::runtime_error("not a valid magnet link: " + ec.message());
        }
      }

      params.save_path =
        options.save_path.empty() ? std::string(".") : options.save_path;

      BSD_CORE::Log::info() << "add torrent to session, save path: "
                            << params.save_path;
      torrent_ = session_.add_torrent(std::move(params));
      if (!torrent_.is_valid()) {
        throw std::runtime_error("libtorrent rejected the torrent");
      }
    }

    void run(std::atomic<bool>& cancel,
             const TorrentDownload::ProgressCallback& progress) {
      using clock = std::chrono::steady_clock;

      const auto started     = clock::now();
      auto       last_report = started;
      auto       last_status = started;
      bool       finished    = false;
      bool       metadata_logged = false;
      std::optional<clock::time_point> last_metadata_warn;

      // Payload stall tracking, see the block inside the loop.
      std::uint64_t last_done = 0;
      bool          stall_warned = false;
      std::optional<clock::time_point> stalled_since;

      while (!finished) {
        if (cancel.load(std::memory_order_relaxed)) {
          torrent_.pause();
          throw std::runtime_error("cancelled");
        }

        poll_alerts(finished, metadata_logged);

        const lt::torrent_status status = torrent_.status();

        if (!status.has_metadata && !metadata_logged && timeout_seconds_ > 0) {
          const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            clock::now() - started);
          if (elapsed.count() >= timeout_seconds_) {
            torrent_.pause();
            throw std::runtime_error(
              "timed out while fetching the torrent metadata, no peer answered "
              "(check the link, DHT / trackers or raise bt_metadata_timeout_seconds)");
          }
        }

        // Metadata phase watchdog: report *why* nothing is happening, without
        // stopping anything. Two cases, because they need different fixes:
        // no tracker answered at all (network / proxy / dead tracker), versus
        // trackers answered but returned no peer (cold swarm / defunct info
        // hash). Aligned with the stall arm rule: silence only becomes news
        // once the engine had a chance to reach the swarm.
        if (!status.has_metadata && !metadata_logged &&
            clock::now() - started >= kMetadataWarnDelay &&
            (!last_metadata_warn ||
             clock::now() - *last_metadata_warn >= kMetadataWarnInterval)) {
          last_metadata_warn = clock::now();
          const auto waited  = std::chrono::duration_cast<std::chrono::seconds>(
            clock::now() - started);
          std::string reason;
          if (!announce_replied_) {
            reason = tracker_errors_ > 0
                       ? "no tracker answered yet (" +
                           std::to_string(tracker_errors_) + " tracker error(s))"
                       : "no tracker replied yet";
          } else {
            reason = "trackers answered but no peer connected";
          }
          BSD_CORE::Log::warn()
            << "bt metadata: still fetching the torrent after " << waited.count()
            << "s, " << reason
            << "; still waiting (--bt-metadata-timeout bounds this)";
        }

        // Payload stall: no completed bytes while no peer is connected.
        //
        // A configured web seed does NOT suspend this check: "url_seeds() is
        // not empty" only means one is configured, and the case this guard
        // exists for is exactly "web seed keeps failing, no peers". A web seed
        // that is actually delivering shows up as progress instead.
        //
        // Libtorrent announces every 15-30 minutes by design, so a freshly
        // added torrent with zero peers is normal. The clock therefore only
        // starts once the torrent proved it could find peers (a tracker
        // replied, or a peer/progress showed up), or after kStallArmDelay as a
        // fallback so tracker-less (DHT only) torrents are covered too.
        if (status.has_metadata) {
          const std::uint64_t done = to_bytes(status.total_wanted_done);
          // num_peers counts *connected* peers (seeds included); slots that are
          // only queued or half-open do not count, which is what "no usable
          // peer" means here. Web seeds are peers too: a web seed that is
          // actually connected shows up in num_peers (and in num_seeds), so it
          // suspends this check while it delivers; a web seed that keeps
          // failing never establishes a connection and therefore cannot hide
          // the stall this guard exists for. Measured with a local HTTP web
          // seed and no BT peers: num_peers=1, num_seeds=1, done growing.
          const int peers = status.num_peers;

          if (!stall_armed_ &&
              (announce_replied_ || peers > 0 || done > 0 ||
               clock::now() - started >= kStallArmDelay)) {
            stall_armed_ = true;
          }

          if (!stall_armed_) {
            last_done = done;
          } else if (done > last_done || peers > 0) {
            if (done > last_done) last_done = done;
            stalled_since.reset();
            stall_warned = false;
          } else {
            if (!stalled_since) stalled_since = clock::now();
            const auto stalled =
              std::chrono::duration_cast<std::chrono::seconds>(
                clock::now() - *stalled_since);
            if (!stall_warned && stalled.count() >= kStallWarnSeconds) {
              stall_warned = true;
              BSD_CORE::Log::warn()
                << "bt stalled: no progress for " << stalled.count()
                << "s, no peers connected; consider --bt-stall-timeout=N "
                   "or cancel";
            }
            if (stall_timeout_seconds_ > 0 &&
                stalled.count() >= stall_timeout_seconds_) {
              torrent_.pause();
              throw std::runtime_error(
                "stalled: no progress for " + std::to_string(stalled.count()) +
                "s with no peers; the payload is kept, re-run to resume "
                "(this error is not retried automatically)");
            }
          }
        }

        const auto now = clock::now();
        // Periodic diagnostic line (every kStatusLogInterval) so an observation
        // run can tell "no peers" apart from "peers that are just slow". The
        // CLI progress line only shows bytes and speed.
        if (status.has_metadata && now - last_status >= kStatusLogInterval) {
          last_status = now;
          BSD_CORE::Log::info()
            << "bt status: peers=" << status.num_peers
            << " seeds=" << status.num_seeds
            << " done=" << to_bytes(status.total_wanted_done)
            << "/" << to_bytes(status.total_wanted)
            << " rate=" << static_cast<double>(status.download_rate) << "B/s";
        }
        if (progress && now - last_report >= kProgressInterval) {
          last_report = now;
          const std::uint64_t total =
            status.has_metadata ? to_bytes(status.total_wanted) : 0;
          const std::uint64_t done =
            status.has_metadata ? to_bytes(status.total_wanted_done) : 0;
          report(progress, done, total,
                 static_cast<double>(status.download_rate), false);
        }

        if (finished) break;
        std::this_thread::sleep_for(kPollInterval);
      }

      // The payload is complete: stop the session instead of seeding.
      torrent_.pause();
      const lt::torrent_status status = torrent_.status();
      const std::uint64_t total =
        status.has_metadata ? to_bytes(status.total_wanted) : 0;
      BSD_CORE::Log::info() << "torrent finished, " << total << " bytes written";
      report(progress, total, total, 0.0, true);

      // Let libtorrent flush pending disk writes before the session dies.
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    void poll_alerts(bool& finished, bool& metadata_logged) {
      std::vector<lt::alert*> alerts;
      session_.pop_alerts(&alerts);

      for (lt::alert* alert : alerts) {
        if (lt::alert_cast<lt::torrent_finished_alert>(alert)) {
          finished = true;
        } else if (lt::alert_cast<lt::metadata_received_alert>(alert)) {
          if (!metadata_logged) {
            metadata_logged = true;
            BSD_CORE::Log::info()
              << "torrent metadata received, starting the download";
          }
        } else if (auto* error =
                     lt::alert_cast<lt::torrent_error_alert>(alert)) {
          throw std::runtime_error("torrent error: " + error->error.message());
        } else if (auto* warning = lt::alert_cast<lt::tracker_warning_alert>(alert)) {
          if (++tracker_warnings_ <= kMaxTrackerLogs)
            BSD_CORE::Log::warn() << "bt tracker warning: "
                                  << visible_text(warning->message());
          observe_alert(alert);
        } else if (auto* error = lt::alert_cast<lt::tracker_error_alert>(alert)) {
          ++tracker_errors_;
          if (tracker_errors_ <= kMaxTrackerLogs)
            BSD_CORE::Log::warn() << "bt tracker error (times in row "
                                  << error->times_in_row << "): "
                                  << describe_error(error->error);
          observe_alert(alert);
        } else if (lt::alert_cast<lt::tracker_reply_alert>(alert)) {
          // A tracker answered: the torrent is reachable, so the stall clock
          // may start. DHT-only torrents are covered by kStallArmDelay.
          announce_replied_ = true;
          observe_alert(alert);
        } else if (auto* seed = lt::alert_cast<lt::url_seed_alert>(alert)) {
          ++web_seed_errors_;
          if (web_seed_errors_ <= kMaxTrackerLogs)
            BSD_CORE::Log::warn() << "bt web seed error: " << seed->server_url()
                                  << " " << describe_error(seed->error);
          observe_alert(alert);
        } else {
          observe_alert(alert);
        }
      }
    }

    // P0: keep the alert stream visible without touching session settings.
    // Tracker and web seed failures are the two places throttling shows up.
    static constexpr int kMaxTrackerLogs = 5;
    // A run with a few dozen distinct alert types is normal (one per event
    // kind); a runaway session can emit hundreds. Past this many types the
    // per-type log line is dropped and the summary lists counts only.
    static constexpr std::size_t kMaxAlertTypes = 50;
    void observe_alert(lt::alert* alert) {
      const int         type = alert->type();
      const std::string name = alert->what();
      const std::string text = alert->message();

      ++alert_counts_[type];
      if (alert_names_.find(type) == alert_names_.end()) {
        if (alert_names_.size() < kMaxAlertTypes) {
          alert_names_[type] = name;
          BSD_CORE::Log::debug() << "bt alert: " << name << " | " << text;
        } else if (!alert_logging_capped_) {
          alert_logging_capped_ = true;
          BSD_CORE::Log::info()
            << "bt alert stream has more than " << kMaxAlertTypes
            << " distinct types, per-type logging disabled (summary keeps counts)";
        }
      }

      const bool looks_limited = text.find("429") != std::string::npos ||
                                 text.find("503") != std::string::npos;
      if (looks_limited) {
        ++rate_limit_hints_;
        if (rate_limit_hints_ <= 3) {
          BSD_CORE::Log::warn() << "bt rate limit hint: " << name << " | " << text;
        }
      }
    }

    void log_alert_summary() const {
      if (alert_counts_.empty())
        return;
      BSD_CORE::Log::info() << "bt alert summary (distinct types: "
                            << alert_counts_.size()
                            << ", rate limit hints: " << rate_limit_hints_
                            << ", tracker warnings: " << tracker_warnings_
                            << ", tracker errors: " << tracker_errors_
                            << ", web seed errors: " << web_seed_errors_ << ")";
      if (alert_logging_capped_) {
        BSD_CORE::Log::info() << "  (more than " << kMaxAlertTypes
                              << " distinct alert types, per-type lines suppressed)";
        return;
      }
      for (const auto& [type, count] : alert_counts_) {
        const auto it = alert_names_.find(type);
        BSD_CORE::Log::info() << "  " << (it == alert_names_.end() ? "?" : it->second)
                              << " x" << count;
      }
    }

    lt::session      session_;
    lt::torrent_handle torrent_;
    int              timeout_seconds_ = 0;
    int              stall_timeout_seconds_ = 0;
    bool             stall_armed_ = false;
    bool             announce_replied_ = false;

    std::map<int, int>         alert_counts_;
    std::map<int, std::string> alert_names_;
    int                        rate_limit_hints_ = 0;
    int                        tracker_warnings_ = 0;
    int                        tracker_errors_ = 0;
    int                        web_seed_errors_ = 0;
    bool                       alert_logging_capped_ = false;
  };

  TorrentDownload::TorrentDownload(const Options& options, SourceKind kind,
                                   std::string source, ProgressCallback progress)
    : impl_(std::make_unique<Impl>(options, kind, source)),
      progress_(std::move(progress)) {}

  TorrentDownload::~TorrentDownload() = default;

  void TorrentDownload::run() {
    try {
      impl_->run(cancel_, progress_);
    } catch (...) {
      impl_->log_alert_summary();
      throw;
    }
    impl_->log_alert_summary();
  }

} // namespace BSD_BT
