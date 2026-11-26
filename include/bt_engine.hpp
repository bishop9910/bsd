#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace BSD_CORE {

  // BitTorrent part of bsd_options, copied out by the C API layer so the
  // engine never has to look at the public (versioned) structs.
  struct BtOptions {
    int         listen_port = 0;              // 0 = let the OS pick one
    int         max_connections = 200;
    bool        enable_dht = true;
    int         metadata_timeout_seconds = 0; // 0 = wait forever
    std::uint64_t limit_rate_bytes = 0;       // 0 = unlimited
    std::string save_path;                    // where the torrent is written
  };

  // Where the torrent comes from: a magnet link or a local .torrent file.
  // A .torrent file carries the metadata up front, so it skips the
  // "fetching metadata" stage.
  enum class BtSourceKind {
    Magnet,
    TorrentFile,
  };

  // One BitTorrent download. Blocking, one torrent per instance; the
  // libtorrent session lives inside and is torn down when run() returns.
  // Unlike Downloader this never touches the handle thread pool: BitTorrent
  // has its own peer/disk threads.
  class BtDownload {
    public:
      using ProgressCallback = std::function<void(std::uint64_t downloaded,
                                                  std::uint64_t total,
                                                  double bytes_per_second,
                                                  bool finished)>;

      BtDownload(const BtOptions& options, BtSourceKind kind, std::string source,
                 ProgressCallback progress);
      ~BtDownload();

      BtDownload(const BtDownload&) = delete;
      BtDownload& operator=(const BtDownload&) = delete;

      // Blocks until the payload is on disk. Throws std::runtime_error on
      // failure; if cancel() was called the message is "cancelled".
      void run();

      // Cancellation can be requested from another thread.
      void cancel() { cancel_.store(true, std::memory_order_relaxed); }
      bool cancelled() const { return cancel_.load(std::memory_order_relaxed); }

    private:
      struct Impl;

      std::unique_ptr<Impl> impl_;
      ProgressCallback      progress_;
      std::atomic<bool>     cancel_{false};
  };

} // namespace BSD_CORE
