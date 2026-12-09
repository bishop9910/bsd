#pragma once

// Project version shared by every bsd_* DLL (bsd_core, bsd_bt) so the two
// libraries cannot drift apart.
namespace BSD_CORE {
  inline constexpr int  version_major  = 0;
  inline constexpr int  version_minor  = 2;
  inline constexpr int  version_patch  = 4;
  inline constexpr int  build_version  = 1;
  inline constexpr bool is_beta        = false;
} // namespace BSD_CORE
