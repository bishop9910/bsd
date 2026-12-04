find_package(fmt CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(LibtorrentRasterbar CONFIG QUIET)

# The BitTorrent engine is its own DLL so it can be shipped and used on its
# own: bsd_bt.dll depends on libtorrent, never on bsd_core.dll. It is only
# built when the `magnet` vcpkg feature pulled libtorrent in.
option(BSD_ENABLE_BT
       "Build the BitTorrent engine DLL (needs libtorrent from the vcpkg feature `magnet`)"
       ON)

if (NOT BSD_ENABLE_BT)
  message(STATUS "bsd_bt: BitTorrent engine disabled (-DBSD_ENABLE_BT=OFF)")
elseif (NOT TARGET LibtorrentRasterbar::torrent-rasterbar)
  message(STATUS "bsd_bt: libtorrent not found, BitTorrent engine DLL not built "
                 "(enable the vcpkg feature with -DVCPKG_MANIFEST_FEATURES=magnet)")
else()
  add_library(bsd_bt SHARED
    bt_engine.cpp
    bt_api.cpp
  )

  target_compile_definitions(bsd_bt PRIVATE BSD_BT_BUILD)
  target_include_directories(bsd_bt PUBLIC ${PROJECT_SOURCE_DIR}/include)

  target_link_libraries(bsd_bt
    PRIVATE
      LibtorrentRasterbar::torrent-rasterbar
      OpenSSL::Crypto
      fmt::fmt
  )

  if (UNIX)
    # dladdr() in include/module_hash.hpp (self fingerprint of the DLL).
    target_link_libraries(bsd_bt PRIVATE ${CMAKE_DL_LIBS})
  endif()

  set_target_properties(bsd_bt PROPERTIES OUTPUT_NAME bsd_bt)

  message(STATUS "bsd_bt: BitTorrent engine enabled (LibtorrentRasterbar::torrent-rasterbar)")
endif()
