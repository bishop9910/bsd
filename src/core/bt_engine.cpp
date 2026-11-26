#include "bt_engine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "log.hpp"

#if BSD_HAVE_LIBTORRENT
#  include <libtorrent/alert_types.hpp>
#  include <libtorrent/error_code.hpp>
#  include <libtorrent/load_torrent.hpp>
#  include <libtorrent/magnet_uri.hpp>
#  include <libtorrent/session.hpp>
#  include <libtorrent/settings_pack.hpp>
#  include <libtorrent/torrent_handle.hpp>
#  include <libtorrent/torrent_status.hpp>
#  include <libtorrent/version.hpp>
#endif

namespace BSD_CORE {

  namespace {

    constexpr auto kPollInterval     = std::chrono::milliseconds(200);
    constexpr auto kProgressInterval = std::chrono::milliseconds(500);

    void report(const BtDownload::ProgressCallback& progress,
                std::uint64_t done, std::uint64_t total, double rate,
                bool finished) {
      if (!progress) return;
      try {
        progress(done, total, rate, finished);
      } catch (...) {
        // A misbehaving client callback must not kill the download.
      }
    }

    std::string not_available_message() {
      return "BitTorrent support is not compiled into this build "
             "(install libtorrent and configure with "
             "-DVCPKG_MANIFEST_FEATURES=magnet)";
    }

  } // namespace

#if BSD_HAVE_LIBTORRENT

  namespace {

    std::uint64_t to_bytes(std::int64_t value) {
      return value > 0 ? static_cast<std::uint64_t>(value) : 0;
    }

  } // namespace

  struct BtDownload::Impl {
    Impl(const BtOptions& options, BtSourceKind kind, const std::string& source)
      : timeout_seconds_(options.metadata_timeout_seconds) {

      lt::settings_pack sp;

      // 2.x has a set_int overload taking the category flags directly; the
      // implicit conversion to int is gone under ABI version 2.
#if LIBTORRENT_VERSION_NUM >= 20000
      sp.set_int(lt::settings_pack::alert_mask,
                 lt::alert_category::error | lt::alert_category::status);
#else
      sp.set_int(lt::settings_pack::alert_mask,
                 static_cast<int>(lt::alert::error_notification |
                                  lt::alert::status_notification));
#endif
      sp.set_int(lt::settings_pack::enable_dht, options.enable_dht ? 1 : 0);
      sp.set_int(lt::settings_pack::connections_limit,
                 std::clamp(options.max_connections, 8, 2000));

      const std::string port =
        std::to_string(std::clamp(options.listen_port, 0, 65535));
      sp.set_str(lt::settings_pack::listen_interfaces,
                 "0.0.0.0:" + port + ",[::]:" + port);

      if (options.limit_rate_bytes > 0) {
        const std::uint64_t limit =
          std::min<std::uint64_t>(options.limit_rate_bytes, 0x7fffffffULL);
        sp.set_int(lt::settings_pack::download_rate_limit,
                   static_cast<int>(limit));
      }

      session_.apply_settings(sp);

      lt::error_code ec;
      lt::add_torrent_params params;
      if (kind == BtSourceKind::TorrentFile) {
        params = lt::load_torrent_file(source, ec, lt::load_torrent_limits{});
        if (ec) {
          throw std::runtime_error("cannot read torrent file `" + source +
                                   "`: " + ec.message());
        }
        Log::info() << "load torrent file: " << source;
      } else {
        params = lt::parse_magnet_uri(source, ec);
        if (ec) {
          throw std::runtime_error("not a valid magnet link: " + ec.message());
        }
      }

      params.save_path =
        options.save_path.empty() ? std::string(".") : options.save_path;

      Log::info() << "add torrent to session, save path: " << params.save_path;
      torrent_ = session_.add_torrent(std::move(params));
      if (!torrent_.is_valid()) {
        throw std::runtime_error("libtorrent rejected the magnet link");
      }
    }

    void run(std::atomic<bool>& cancel,
             const BtDownload::ProgressCallback& progress) {
      using clock = std::chrono::steady_clock;

      const auto started     = clock::now();
      auto       last_report = started;
      bool       finished    = false;
      bool       metadata_logged = false;

      while (!finished) {
        if (cancel.load(std::memory_order_relaxed)) {
          torrent_.pause();
          throw std::runtime_error("cancelled");
        }

        poll_alerts(finished, metadata_logged);

        const lt::torrent_status status = torrent_.status();

        if (!status.has_metadata && timeout_seconds_ > 0) {
          const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            clock::now() - started);
          if (elapsed.count() >= timeout_seconds_) {
            torrent_.pause();
            throw std::runtime_error(
              "timed out while fetching the torrent metadata, no peer answered "
              "(check the link, DHT / trackers or raise bt_metadata_timeout_seconds)");
          }
        }

        const auto now = clock::now();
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
      Log::info() << "torrent finished, " << total << " bytes written";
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
            Log::info() << "torrent metadata received, starting the download";
          }
        } else if (auto* error =
                     lt::alert_cast<lt::torrent_error_alert>(alert)) {
          throw std::runtime_error("torrent error: " + error->error.message());
        }
      }
    }

    lt::session      session_;
    lt::torrent_handle torrent_;
    int              timeout_seconds_ = 0;
  };

#else

  struct BtDownload::Impl {
    Impl(const BtOptions&, BtSourceKind, const std::string&) {}
    void run(std::atomic<bool>&, const BtDownload::ProgressCallback&) {
      throw std::runtime_error(not_available_message());
    }
  };

#endif

  BtDownload::BtDownload(const BtOptions& options, BtSourceKind kind,
                         std::string source, ProgressCallback progress)
    : impl_(std::make_unique<Impl>(options, kind, source)),
      progress_(std::move(progress)) {}

  BtDownload::~BtDownload() = default;

  void BtDownload::run() {
    impl_->run(cancel_, progress_);
  }

} // namespace BSD_CORE
