#include <pace/version.hpp>

namespace pace
{
// Compiled into the library, so this is the header version of the library's own build, not the caller's.
version_info version() noexcept
{
    return header_version;
}
} // namespace pace
