/*
 * bsd_bt public C API: the BitTorrent engine as its own DLL.
 *
 * bsd_bt.dll / libbsd_bt.so has no dependency on bsd_core.dll: it links
 * libtorrent (plus fmt) and nothing else from this project. A caller that
 * only needs HTTP keeps using bsd_core.dll, a caller that only needs
 * BitTorrent keeps using bsd_bt.dll, and the CLI links both and picks one per
 * URL. bsd_bt.dll is only produced when the `magnet` vcpkg feature (libtorrent)
 * is enabled, see the README.
 *
 * All strings are UTF-8, NUL terminated, and owned by the caller unless
 * stated otherwise. Returned const char* pointers stay valid until the next
 * call on the same thread (bsd_bt_last_error) or forever (bsd_bt_version).
 *
 * Typical use:
 *
 *   bsd_bt_init();
 *   bsd_bt_options o = {0};
 *   o.struct_size = sizeof(o);
 *   o.dir = "downloads";
 *   bsd_bt_handle* h = bsd_bt_handle_create(&o);
 *   bsd_bt_request r = {0};
 *   r.struct_size = sizeof(r);
 *   r.source = "magnet:?xt=urn:btih:...";
 *   bsd_bt_download(h, &r, progress_cb, user);
 *   bsd_bt_handle_destroy(h);
 *   bsd_bt_cleanup();
 *
 * bsd_bt_download blocks until the payload is on disk; call it from a worker
 * thread in a GUI. bsd_bt_handle_cancel() may be called from any thread.
 *
 * Rate limiting: this engine does not throttle itself in response to server
 * responses. A web seed's HTTP status is not observable through libtorrent
 * alerts, and tracker rate limiting has no causal knob on the download, so the
 * engine only reports (rate limit hints, tracker / web seed errors, progress)
 * and leaves backoff to libtorrent. Stall detection is the only automatic stop.
 *
 * Structs only ever grow at the end: a client built against an older header
 * keeps working because every field is read only when .struct_size covers it.
 */
#ifndef BSD_BSD_BT_H
#define BSD_BSD_BT_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(BSD_BT_BUILD)
#    define BSD_BT_API __declspec(dllexport)
#  else
#    define BSD_BT_API __declspec(dllimport)
#  endif
#else
#  define BSD_BT_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define BSD_BT_API_VERSION 2

typedef enum bsd_bt_status {
  BSD_BT_OK = 0,
  BSD_BT_ERROR = 1,            /* non retryable error (bad torrent, no peers) */
  BSD_BT_ERROR_CANCELLED = 2,  /* bsd_bt_handle_cancel() was requested        */
  BSD_BT_ERROR_INVALID_ARG = 3 /* bad handle / request / options              */
} bsd_bt_status;

/* Where the torrent comes from. AUTO treats a "magnet:" prefix as a magnet
 * link and anything else as a path to a local .torrent file. */
typedef enum bsd_bt_source_kind {
  BSD_BT_SOURCE_AUTO = 0,
  BSD_BT_SOURCE_MAGNET = 1,
  BSD_BT_SOURCE_TORRENT_FILE = 2
} bsd_bt_source_kind;

/* Same numbering as bsd_log_level in bsd_core.h. */
typedef enum bsd_bt_log_level {
  BSD_BT_LOG_TRACE = 0,
  BSD_BT_LOG_DEBUG = 1,
  BSD_BT_LOG_INFO = 2,
  BSD_BT_LOG_WARN = 3,
  BSD_BT_LOG_ERROR = 4,
  BSD_BT_LOG_OFF = 5
} bsd_bt_log_level;

/* BitTorrent session options. Zero the struct, then set struct_size. */
typedef struct bsd_bt_options {
  size_t struct_size;                     /* sizeof(bsd_bt_options)          */
  const char* dir;                        /* fallback save path, "." default */
  int listen_port;                        /* 0 = the OS picks a free port    */
  int max_connections;                    /* 0 = default 200, clamp 8..2000  */
  int enable_dht;                         /* nonzero = on (default)          */
  int metadata_timeout_seconds;           /* magnet only, 0 = wait forever   */
  const char* save_path;                  /* NULL = use `dir`                */
  uint64_t limit_rate_bytes_per_second;   /* session limit, 0 = unlimited    */
  /* Payload stall timeout, 0 = off (default). "Stalled" means: no bytes
   * completed for N seconds while no peer is connected. A configured web seed
   * does not suspend the check: "web seed configured" is not "web seed
   * working", and a web seed that keeps failing is exactly the hang this is
   * for. The clock starts only after the torrent proved it can reach the
   * swarm (a tracker replied, or a peer/progress appeared) or 5 minutes after
   * the torrent was added, so a freshly added cold torrent does not warn.
   * A separate WARN is logged once after 60 s of the same condition, so a hung
   * download is visible even with this set to 0. Libtorrent announces every
   * 15-30 min by design, so a 0-peer torrent can be healthy for minutes; keep
   * this opt-in. When it fires the error is NOT retried automatically: the
   * payload is kept and re-running the same source resumes it. */
  int stall_timeout_seconds;
  /* Proxy for tracker and peer traffic: "socks5://127.0.0.1:7890" or
   * "http://127.0.0.1:8080"; "user:pass@" is accepted for both. NULL or ""
   * means a direct connection (default).
   *
   * This is the workaround for hosts behind a fake-IP proxy: the domain is
   * resolved to a placeholder address that nothing can route to, libtorrent
   * then skips every tracker announce (error 180), and peer discovery degrades
   * to DHT only. With a proxy set, the tracker hostnames are resolved and the
   * connections are made by the proxy, so the placeholder never has to be
   * routable. SOCKS5 also carries UDP (UDP ASSOCIATE) when the proxy supports
   * it, which is what UDP trackers need; HTTP proxies only cover TCP.
   *
   * libtorrent replaces its listen sockets with a single proxy-facing one, so
   * no inbound peer connections arrive while a proxy is set (downloads still
   * work, just with fewer peers). */
  const char* bt_proxy;
} bsd_bt_options;

/* One torrent. Zero the struct, then set struct_size. */
typedef struct bsd_bt_request {
  size_t struct_size;                     /* sizeof(bsd_bt_request)          */
  const char* source;                     /* magnet link or .torrent path    */
  int source_kind;                        /* bsd_bt_source_kind, 0 = AUTO    */
} bsd_bt_request;

/* Called roughly every 500 ms and once with finished != 0 after the payload
 * is on disk. For magnet links `total` stays 0 until the metadata (the file
 * list) has been fetched, so "downloaded == 0 && total == 0 && !finished"
 * means "fetching metadata". A .torrent file carries the metadata up front. */
typedef void (*bsd_bt_progress_fn)(void* user,
                                   uint64_t downloaded,
                                   uint64_t total,
                                   double bytes_per_second,
                                   int finished);

/* Called for every log line that is not silenced. */
typedef void (*bsd_bt_log_fn)(void* user, int level, const char* message);

typedef struct bsd_bt_handle bsd_bt_handle;

/* Version string of the engine: project version, build number, the libtorrent
 * version it was built against and the SHA-256 of the bsd_bt library file that
 * is loaded, e.g. "0.2.4+1(beta)-[libtorrent:2.1.2.0]-[SHA256:...]".
 * Static storage, valid forever. */
BSD_BT_API const char* bsd_bt_version(void);

/* Initialize / release the engine. Reference counted; handle create and
 * destroy also retain / release it. bsd_bt_init returns 0 on success. */
BSD_BT_API int  bsd_bt_init(void);
BSD_BT_API void bsd_bt_cleanup(void);

/* Create a session. Returns NULL on failure (see bsd_bt_last_error). */
BSD_BT_API bsd_bt_handle* bsd_bt_handle_create(const bsd_bt_options* options);

/* Destroy a session. No download may be running on it at this point. */
BSD_BT_API void bsd_bt_handle_destroy(bsd_bt_handle* handle);

/* Ask the download currently running on this handle to stop. Thread safe. */
BSD_BT_API void bsd_bt_handle_cancel(bsd_bt_handle* handle);

/* Run one torrent (blocking). Returns a bsd_bt_status value.
 *
 * Everything is written below save_path (or dir), keeping the layout described
 * by the torrent. The call returns BSD_BT_OK once the payload is on disk, then
 * stops the session instead of seeding. Re-adding the same torrent re-checks
 * the already downloaded files and continues from there. A .torrent file is
 * only read, never written or moved. A magnet link with no metadata yet may
 * wait forever; bound that with bsd_bt_options.metadata_timeout_seconds. */
BSD_BT_API int bsd_bt_download(bsd_bt_handle* handle,
                               const bsd_bt_request* request,
                               bsd_bt_progress_fn progress,
                               void* progress_user);

/* Human readable message for the last failing call on this thread. */
BSD_BT_API const char* bsd_bt_last_error(void);

/* Logging configuration (process wide, per DLL). */
BSD_BT_API void bsd_bt_set_log_silent(int silent);
BSD_BT_API void bsd_bt_set_log_console(int enabled);
BSD_BT_API void bsd_bt_set_log_level(int level);      /* bsd_bt_log_level    */
BSD_BT_API void bsd_bt_set_log_file(const char* path);/* NULL / "" = no file */
BSD_BT_API void bsd_bt_set_log_callback(bsd_bt_log_fn callback, void* user);

#ifdef __cplusplus
}
#endif

#endif /* BSD_BSD_BT_H */
