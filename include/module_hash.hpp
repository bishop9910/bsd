#pragma once

// Internal helper, not part of the published C API.
//
// bsd_core.dll, bsd_bt.dll and bsd.exe describe themselves: the version string
// each one reports carries the SHA-256 of the file it was loaded from, so a
// user can check that the DLL next to bsd.exe is the build the CLI printed.
// Everything needed for that lives here.

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <openssl/evp.h>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <dlfcn.h>
#endif

namespace BSD_CORE {

  // File the given symbol was loaded from (a DLL/SO, or the executable itself).
  inline std::filesystem::path module_path_from_symbol(const void* symbol) {
  #if defined(_WIN32)
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(symbol), &module))
      throw std::runtime_error("GetModuleHandleExW failed");

    std::vector<wchar_t> buf(MAX_PATH);
    while (true) {
      DWORD len = ::GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
      if (len == 0) throw std::runtime_error("GetModuleFileNameW failed");
      if (len < buf.size()) return std::filesystem::path(std::wstring(buf.data(), len));
      buf.resize(buf.size() * 2);
    }
  #else
    Dl_info info{};
    if (::dladdr(symbol, &info) == 0 || info.dli_fname == nullptr)
      throw std::runtime_error("dladdr failed");
    return std::filesystem::path(info.dli_fname);
  #endif
  }

  // Lowercase hex SHA-256 of a file; empty string when the file cannot be read.
  // Never throws: a version string is not worth failing the process over.
  inline std::string file_sha256_or_empty(const std::filesystem::path& path) {
    try {
      std::ifstream ifs(path, std::ios::binary);
      if (!ifs) return {};

      EVP_MD_CTX* ctx = EVP_MD_CTX_new();
      if (!ctx) return {};

      if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(ctx);
        return {};
      }

      std::vector<char> buf(1 << 20);   // 1MB
      while (ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        std::streamsize n = ifs.gcount();
        if (n > 0 && EVP_DigestUpdate(ctx, buf.data(), static_cast<std::size_t>(n)) != 1) {
          EVP_MD_CTX_free(ctx);
          return {};
        }
      }

      unsigned char out[EVP_MAX_MD_SIZE];
      unsigned int  out_len = 0;
      if (EVP_DigestFinal_ex(ctx, out, &out_len) != 1) {
        EVP_MD_CTX_free(ctx);
        return {};
      }
      EVP_MD_CTX_free(ctx);

      static const char* hex = "0123456789abcdef";
      std::string result;
      result.reserve(out_len * 2);
      for (unsigned int i = 0; i < out_len; ++i) {
        result.push_back(hex[out[i] >> 4]);
        result.push_back(hex[out[i] & 0x0F]);
      }
      return result;
    } catch (...) {
      return {};
    }
  }

  // SHA-256 of the module `symbol` lives in, "unavailable" when it cannot be
  // computed (the caller just prints it).
  inline std::string module_sha256_or_unavailable(const void* symbol) {
    try {
      const std::string hash = file_sha256_or_empty(module_path_from_symbol(symbol));
      return hash.empty() ? std::string("unavailable") : hash;
    } catch (...) {
      return "unavailable";
    }
  }

} // namespace BSD_CORE
