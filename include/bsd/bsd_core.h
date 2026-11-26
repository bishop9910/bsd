/*
 * bsd_core public C API.
 *
 * This header is the only header a library consumer (e.g. a GUI) needs.
 * The whole downloader lives in bsd_core.dll / libbsd_core.so; the CLI in
 * src/cli is just one client of this API.
 *
 * All strings are UTF-8, NUL terminated, and owned by the caller unless
 * stated otherwise. Returned const char* pointers stay valid until the next
 * call on the same thread (bsd_last_error) or forever (bsd_version).
 *
 * Two engines sit behind the same API:
 *   - HTTP/HTTPS: libcurl + the worker thread pool of the handle
 *   - BitTorrent: libtorrent session, one per download; the torrent comes
 *     either from a magnet: link or from a local .torrent file
 * bsd_download() looks at the URL (or at bsd_request.protocol) and picks
 * one of them. Magnet support is optional at build time, see
 * bsd_has_magnet_support().
 *
 * Typical use:
 *
 *   bsd_init();
 *   bsd_options o = {0};
 *   o.struct_size = sizeof(o);
 *   o.threads = 8;
 *   bsd_handle* h = bsd_handle_create(&o);
 *   bsd_request r = {0};
 *   r.struct_size = sizeof(r);
 *   r.url = "https://example.com/file.bin";
 *   bsd_download(h, &r, progress_cb, user);
 *   bsd_handle_destroy(h);
 *   bsd_cleanup();
 *
 * bsd_download blocks until the file is finished; call it from a worker
 * thread in a GUI. bsd_handle_cancel() may be called from any thread and
 * makes the running download stop as soon as possible.
 *
 * Structs only ever grow at the end: a client built against an older header
 * keeps working because every field is read only when bsd_*_options.struct_size
 * covers it.
 */
#ifndef BSD_BSD_CORE_H
#define BSD_BSD_CORE_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#  if defined(BSD_CORE_BUILD)
#    define BSD_API __declspec(dllexport)
#  else
#    define BSD_API __declspec(dllimport)
#  endif
#else
#  define BSD_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* 1: HTTP/HTTPS only. 2: adds the BitTorrent engine and the trailing
 * bsd_options / bsd_request fields. Older clients keep working (see above). */
#define BSD_CORE_API_VERSION 2

typedef enum bsd_status {
  BSD_OK = 0,
  BSD_ERROR = 1,            /* non retryable error                        */
  BSD_ERROR_RETRYABLE = 2,  /* transient error, the caller may retry      */
  BSD_ERROR_CANCELLED = 3,  /* bsd_handle_cancel() was requested          */
  BSD_ERROR_INVALID_ARG = 4,/* bad handle / request / options             */
  BSD_ERROR_UNSUPPORTED = 5 /* protocol not available in this build       */
} bsd_status;

typedef enum bsd_log_level {
  BSD_LOG_TRACE = 0,
  BSD_LOG_DEBUG = 1,
  BSD_LOG_INFO = 2,
  BSD_LOG_WARN = 3,
  BSD_LOG_ERROR = 4,
  BSD_LOG_OFF = 5
} bsd_log_level;

/* Which engine should run the request. */
typedef enum bsd_protocol {
  BSD_PROTOCOL_AUTO = 0,   /* magnet: -> magnet, existing .torrent file
                              -> torrent engine, anything else -> HTTP    */
  BSD_PROTOCOL_HTTP = 1,   /* force the HTTP/HTTPS engine                */
  BSD_PROTOCOL_MAGNET = 2, /* force BitTorrent, url is a magnet link     */
  BSD_PROTOCOL_TORRENT = 3 /* force BitTorrent, url is a .torrent path   */
} bsd_protocol;

/* Download session options. Zero the struct, then set struct_size.
 * Fields appended after header version 1 are documented in their comment. */
typedef struct bsd_options {
  size_t struct_size;                     /* sizeof(bsd_options)             */
  const char* dir;                        /* download directory, "." default */
  int threads;                            /* worker threads, default 16      */
  int retry;                              /* retries, used by clients        */
  int timeout_seconds;                    /* per request timeout, default 90 */
  int continue_download;                  /* resume from .meta/.part         */
  uint64_t limit_rate_bytes_per_second;   /* global limit, 0 = unlimited     */
  const char* proxy;                      /* may be NULL                     */
  const char* user_agent;                 /* may be NULL                     */
  const char* const* headers;             /* may be NULL, UTF-8 "K: V" lines */
  size_t header_count;

  /* --- BitTorrent. Only read when struct_size covers the field. --------- */
  int bt_listen_port;                     /* 0 = the OS picks a free port    */
  int bt_max_connections;                 /* 0 = default 200, clamp 8..2000  */
  int bt_enable_dht;                      /* 0 = off, default on             */
  int bt_metadata_timeout_seconds;        /* magnet wait, 0 = forever        */
  const char* bt_save_path;               /* NULL = use `dir`                */
} bsd_options;

/* One download request. Zero the struct, then set struct_size. */
typedef struct bsd_request {
  size_t struct_size;                     /* sizeof(bsd_request)             */
  const char* url;                        /* required                        */
  const char* output;                     /* NULL = take name from server    */
  const char* checksum;                   /* NULL = no hash check            */

  /* --- header version 2 ------------------------------------------------ */
  int protocol;                           /* bsd_protocol, 0 = AUTO          */
} bsd_request;

/* Called from a core thread roughly every 500 ms and once with finished != 0
 * after a successful download. For magnet links `total` stays 0 until the
 * torrent metadata (the file list) has been fetched from the swarm, so
 * "downloaded == 0 && total == 0 && !finished" means "fetching metadata".
 * A .torrent file already carries the metadata, so its numbers are real from
 * the first callback. */
typedef void (*bsd_progress_fn)(void* user,
                                uint64_t downloaded,
                                uint64_t total,
                                double bytes_per_second,
                                int finished);

/* Called for every log line that is not silenced. */
typedef void (*bsd_log_fn)(void* user, int level, const char* message);

typedef struct bsd_handle bsd_handle;

/* Version string of the core library (includes build info). */
BSD_API const char* bsd_version(void);

/* 1 when this build has the BitTorrent engine (magnet links and .torrent
 * files), 0 otherwise (bsd_download then returns BSD_ERROR_UNSUPPORTED for
 * both). Check it once at startup to grey out the BitTorrent UI instead of
 * failing per download. */
BSD_API int bsd_has_magnet_support(void);

/* Initialize / release the core. Reference counted; bsd_handle_create and
 * bsd_handle_destroy also retain / release it, so calling these is
 * optional but recommended. bsd_init returns 0 on success. */
BSD_API int  bsd_init(void);
BSD_API void bsd_cleanup(void);

/* Create a download session. Returns NULL on failure (see bsd_last_error). */
BSD_API bsd_handle* bsd_handle_create(const bsd_options* options);

/* Destroy a session. No download may be running on it at this point. */
BSD_API void bsd_handle_destroy(bsd_handle* handle);

/* Ask the download currently running on this handle to stop. Thread safe.
 * Works for both engines. */
BSD_API void bsd_handle_cancel(bsd_handle* handle);

/* Run one download (blocking). Returns a bsd_status value.
 *
 * HTTP/HTTPS: `output` is the target file name and `checksum` is verified
 * after the transfer.
 *
 * BitTorrent (url is a magnet: link, or the path of a local .torrent file):
 * `output` and `checksum` are ignored (a torrent may contain many files, and
 * BitTorrent hashes every piece itself); everything is written below
 * `bt_save_path` (or `dir`), keeping the layout described by the torrent. The
 * call returns BSD_OK once all payload is on disk, then stops the session
 * instead of seeding. Re-adding the same torrent re-checks the already
 * downloaded files and continues from there. A .torrent file is only read,
 * never written or moved. A magnet link with no metadata yet may sit at
 * total == 0 forever; bound that with bsd_options.bt_metadata_timeout_seconds. */
BSD_API int bsd_download(bsd_handle* handle,
                         const bsd_request* request,
                         bsd_progress_fn progress,
                         void* progress_user);

/* Human readable message for the last failing call on this thread. */
BSD_API const char* bsd_last_error(void);

/* Logging configuration (process wide, shared by all handles). */
BSD_API void bsd_set_log_silent(int silent);
BSD_API void bsd_set_log_console(int enabled);
BSD_API void bsd_set_log_level(int level);          /* bsd_log_level        */
BSD_API void bsd_set_log_file(const char* path);    /* NULL / "" = no file  */
BSD_API void bsd_set_log_callback(bsd_log_fn callback, void* user);
/* Write one message through the core logger (handy for client code). */
BSD_API void bsd_log_message(int level, const char* message);

#ifdef __cplusplus
}
#endif

#endif /* BSD_BSD_CORE_H */
