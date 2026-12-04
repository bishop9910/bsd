find_package(CLI11 CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)

add_executable(bsd
  main.cpp
  option.cpp
  ${PROJECT_SOURCE_DIR}/src/res/res.rc
)

target_include_directories(bsd PRIVATE ${PROJECT_SOURCE_DIR}/include)

target_link_libraries(bsd PRIVATE
  bsd_core
  OpenSSL::Crypto
  CLI11::CLI11
)

if (UNIX)
  # dladdr() in include/module_hash.hpp (own-version fingerprint).
  target_link_libraries(bsd PRIVATE ${CMAKE_DL_LIBS})
endif()

# bsd.exe is the composition point of the two engines: it links bsd_core.dll
# (HTTP) and, when that target exists, bsd_bt.dll (BitTorrent), and picks one
# per URL. Both DLLs stay usable on their own.
option(BSD_CLI_WITH_BT
       "Link the BitTorrent engine into bsd.exe when bsd_bt.dll is built"
       ON)

set(_cli_with_bt FALSE)
if (TARGET bsd_bt AND BSD_CLI_WITH_BT)
  set(_cli_with_bt TRUE)
  target_link_libraries(bsd PRIVATE bsd_bt)
  target_compile_definitions(bsd PRIVATE BSD_HAVE_BT=1)
elseif (TARGET bsd_bt)
  message(STATUS "bsd: BitTorrent engine not linked into the CLI "
                 "(-DBSD_CLI_WITH_BT=OFF), bsd_bt.dll is still built")
endif()

if (WIN32)
  # bsd.exe loads the engines at runtime; keep the DLLs (and the DLLs they
  # import) next to the executable.
  add_custom_command(TARGET bsd POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:bsd_core>" "$<TARGET_FILE_DIR:bsd>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_RUNTIME_DLLS:bsd_core> "$<TARGET_FILE_DIR:bsd>"
    COMMAND_EXPAND_LISTS
    COMMENT "Deploying bsd_core.dll and its runtime dependencies"
  )

  if (_cli_with_bt)
    add_custom_command(TARGET bsd POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              "$<TARGET_FILE:bsd_bt>" "$<TARGET_FILE_DIR:bsd>"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different
              $<TARGET_RUNTIME_DLLS:bsd_bt> "$<TARGET_FILE_DIR:bsd>"
      COMMAND_EXPAND_LISTS
      COMMENT "Deploying bsd_bt.dll and its runtime dependencies"
    )
  endif()

  # $<TARGET_RUNTIME_DLLS> does not report every transitive dependency of the
  # engine DLLs (e.g. OpenSSL and zlib imported through libcurl). When the
  # project is configured with the vcpkg toolchain, deploy the whole runtime
  # bin directory as well so bsd.exe can be started from anywhere.
  if (DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
    set(_vcpkg_bin "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin")
    if (EXISTS "${_vcpkg_bin}")
      file(GLOB _vcpkg_runtime_dlls "${_vcpkg_bin}/*.dll")
      add_custom_command(TARGET bsd POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${_vcpkg_runtime_dlls} "$<TARGET_FILE_DIR:bsd>"
        COMMAND_EXPAND_LISTS
        COMMENT "Deploying vcpkg runtime DLLs"
      )
    endif()
  endif()
endif()
