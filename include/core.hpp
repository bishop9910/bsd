#include <iostream>
#include <vector>

#include "version.hpp"

#ifndef BSD_CORE_
#define BSD_CORE_

namespace BSD_CORE {
  // {major, minor, patch} of version.hpp; versionToString() formats it.
  extern const std::vector<int> version;
}

#endif
