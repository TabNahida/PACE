#pragma once

// The PACE release these headers belong to. A release changes these macros and set_version in xmake.lua together;
// scripts/check_version.py fails CI when they disagree. Named modules cannot export macros: a program that imports
// PACE and needs them includes this header as well.

#include <pace/runtime/requirements.hpp>

#include <string_view>

/// Major version: incompatible API changes.
#define PACE_VERSION_MAJOR 1 // NOLINT(modernize-macro-to-enum): usable in #if
/// Minor version: compatible additions.
#define PACE_VERSION_MINOR 5 // NOLINT(modernize-macro-to-enum): usable in #if
/// Patch version: compatible fixes.
#define PACE_VERSION_PATCH 0 // NOLINT(modernize-macro-to-enum): usable in #if
/// Pre-release label without its leading '-', such as "beta.3"; "" for a final release.
#define PACE_VERSION_PRERELEASE "alpha.2"
/// The full version, "MAJOR.MINOR.PATCH" followed by "-PRERELEASE" when there is a label.
#define PACE_VERSION_STRING "1.5.0-alpha.2"
/// MAJOR * 1000000 + MINOR * 1000 + PATCH, for `#if PACE_VERSION_NUMBER >= ...`. The pre-release label is not part
/// of it: 1.0.0-beta.3 and 1.0.0 have the same number.
#define PACE_VERSION_NUMBER (PACE_VERSION_MAJOR * 1000000 + PACE_VERSION_MINOR * 1000 + PACE_VERSION_PATCH)

namespace pace
{
/// A PACE version. The strings refer to static storage.
struct version_info
{
    int major = 0;
    int minor = 0;
    int patch = 0;
    /// Pre-release label without its leading '-'; empty for a final release.
    std::string_view prerelease{};
    /// The full version, such as "1.0.0-beta.3".
    std::string_view string{};

    /// major * 1000000 + minor * 1000 + patch, like PACE_VERSION_NUMBER.
    [[nodiscard]] constexpr int number() const noexcept
    {
        return major * 1000000 + minor * 1000 + patch;
    }

    friend constexpr bool operator==(const version_info&, const version_info&) noexcept = default;
};

/// The version of the PACE headers this translation unit was compiled with.
inline constexpr version_info header_version{
    .major = PACE_VERSION_MAJOR,
    .minor = PACE_VERSION_MINOR,
    .patch = PACE_VERSION_PATCH,
    .prerelease = PACE_VERSION_PRERELEASE,
    .string = PACE_VERSION_STRING,
};

/// The version the linked PACE library was built with. It differs from header_version only when the program's
/// headers and its library come from different releases.
[[nodiscard]] version_info version() noexcept;
} // namespace pace
