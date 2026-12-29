#include "node/version.hpp"

namespace rme::node {

std::string_view version() noexcept {
  return "rme_node " RME_VERSION " commit " RME_COMMIT " mode " RME_MODE " toolchain " RME_TOOLCHAIN
#ifdef __clang__
         " compiler " __VERSION__;
#else
         " compiler gcc " __VERSION__;
#endif
}

}  // namespace rme::node
