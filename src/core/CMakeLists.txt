set(SOURCES
  core.cpp
  thread_pool.cpp
  file_name.cpp
  download.cpp
  utils.cpp
  curl.cpp
  meta.cpp
  hash.cpp
  chunk.cpp
  rate_limiter.cpp
  bt_engine.cpp
  c_api.cpp
)

add_library(bsd_core SHARED ${SOURCES})

target_compile_definitions(bsd_core PRIVATE BSD_CORE_BUILD)

target_include_directories(bsd_core PUBLIC ${PROJECT_SOURCE_DIR}/include)

find_package(CURL CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(fmt CONFIG REQUIRED)

# --- BitTorrent engine ------------------------------------------------------
# libtorrent is optional: without it bsd_core still builds and magnet links
# report BSD_ERROR_UNSUPPORTED. Enable it with
#   cmake --preset=msvc -DVCPKG_MANIFEST_FEATURES=magnet
option(BSD_ENABLE_MAGNET
       "Build the BitTorrent engine (needs libtorrent from the vcpkg feature `magnet`)"
       ON)

set(BSD_HAVE_LIBTORRENT 0)
set(BSD_LIBTORRENT_TARGET "")

if (BSD_ENABLE_MAGNET)
  find_package(LibtorrentRasterbar CONFIG QUIET)
  if (TARGET LibtorrentRasterbar::torrent-rasterbar)
    set(BSD_HAVE_LIBTORRENT 1)
    set(BSD_LIBTORRENT_TARGET LibtorrentRasterbar::torrent-rasterbar)
  endif()
endif()

target_link_libraries(bsd_core
  PRIVATE
    CURL::libcurl
    OpenSSL::Crypto
    fmt::fmt
)

target_compile_definitions(bsd_core PRIVATE BSD_HAVE_LIBTORRENT=${BSD_HAVE_LIBTORRENT})

if (BSD_LIBTORRENT_TARGET)
  target_link_libraries(bsd_core PRIVATE ${BSD_LIBTORRENT_TARGET})
  message(STATUS "bsd_core: BitTorrent engine enabled (${BSD_LIBTORRENT_TARGET})")
elseif (BSD_ENABLE_MAGNET)
  message(STATUS "bsd_core: libtorrent not found, magnet links return "
                 "BSD_ERROR_UNSUPPORTED (enable the vcpkg feature with "
                 "-DVCPKG_MANIFEST_FEATURES=magnet)")
else()
  message(STATUS "bsd_core: BitTorrent engine disabled (-DBSD_ENABLE_MAGNET=OFF)")
endif()

if (WIN32)
  # timeBeginPeriod() used by the global rate limiter.
  target_link_libraries(bsd_core PRIVATE winmm)
endif()

set_target_properties(bsd_core PROPERTIES OUTPUT_NAME bsd_core)
