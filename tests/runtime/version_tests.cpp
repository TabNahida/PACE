// The version macros, pace::header_version and the library's pace::version() describe the same release.
#include <pace/runtime.hpp>
#include "support/pace_test.hpp"

#include <string>
#include <string_view>
#include <type_traits>

namespace
{
std::string compose(int major, int minor, int patch, std::string_view prerelease)
{
    std::string text = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
    if (!prerelease.empty())
    {
        text += "-";
        text += prerelease;
    }
    return text;
}
} // namespace

static_assert(std::is_same_v<decltype(PACE_VERSION_MAJOR), int>);
static_assert(std::is_same_v<decltype(PACE_VERSION_NUMBER), int>);
static_assert(PACE_VERSION_NUMBER == PACE_VERSION_MAJOR * 1000000 + PACE_VERSION_MINOR * 1000 + PACE_VERSION_PATCH);
static_assert(pace::header_version.number() == PACE_VERSION_NUMBER);
static_assert(pace::header_version.string == PACE_VERSION_STRING);
static_assert(pace::header_version.prerelease == PACE_VERSION_PRERELEASE);
static_assert(noexcept(pace::version()));

// The number is usable by the preprocessor.
#if PACE_VERSION_NUMBER < 1000000
#error "PACE_VERSION_NUMBER is below 1.0.0"
#endif

TEST_CASE("the library reports the version of the headers it was built with")
{
    const pace::version_info library = pace::version();
    CHECK(library == pace::header_version);
    CHECK(library.major == PACE_VERSION_MAJOR);
    CHECK(library.minor == PACE_VERSION_MINOR);
    CHECK(library.patch == PACE_VERSION_PATCH);
    CHECK(library.prerelease == PACE_VERSION_PRERELEASE);
    CHECK(library.string == PACE_VERSION_STRING);
    CHECK(library.number() == PACE_VERSION_NUMBER);
}

TEST_CASE("the version string is formatted from its components")
{
    CHECK(
        compose(PACE_VERSION_MAJOR, PACE_VERSION_MINOR, PACE_VERSION_PATCH, PACE_VERSION_PRERELEASE)
        == PACE_VERSION_STRING
    );
    const pace::version_info library = pace::version();
    CHECK(compose(library.major, library.minor, library.patch, library.prerelease) == library.string);
    CHECK(!library.prerelease.starts_with('-'));
}

TEST_CASE("version numbers order releases by major, then minor, then patch")
{
    const auto number = [](int major, int minor, int patch)
    { return pace::version_info{.major = major, .minor = minor, .patch = patch}.number(); };
    CHECK(number(1, 0, 0) == 1000000);
    CHECK(number(1, 2, 3) == 1002003);
    CHECK(number(0, 6, 1) < number(1, 0, 0));
    CHECK(number(1, 0, 0) < number(1, 0, 1));
    CHECK(number(1, 0, 999) < number(1, 1, 0));
    CHECK(number(1, 999, 999) < number(2, 0, 0));
    CHECK(number(PACE_VERSION_MAJOR, PACE_VERSION_MINOR, PACE_VERSION_PATCH) < number(PACE_VERSION_MAJOR + 1, 0, 0));
    // The pre-release label does not take part: a pre-release and its final release share a number.
    CHECK(pace::version_info{.major = 1, .prerelease = "beta.3"}.number() == number(1, 0, 0));
}
