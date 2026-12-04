# Version

[简体中文](version.zh.md) · [Runtime](README.md)

## Overview

The PACE version, at compile time as macros and constants and at run time from the library, so a program can
check which release it was built against and which one it is linked with.

| Header | Package config |
|:--|:--|
| `<pace/version.hpp>` (also `<pace/runtime.hpp>`) | always included |

`version()` is defined in the runtime library (`pace_runtime`), which installs the header.

With C++ named modules, `import pace.runtime;` exports `version_info`, `header_version` and `version()`. Modules
cannot export macros: a program that imports PACE and needs `PACE_VERSION_*` includes `<pace/version.hpp>` as well,
before its imports.

## Synopsis

```cpp
#include <pace/runtime.hpp>

#include <iostream>

#if PACE_VERSION_NUMBER < 1000000
#error "this program needs PACE 1.0 or newer"
#endif

int main()
{
    const pace::version_info library = pace::version();
    std::cout << "PACE " << library.string << '\n';
    if (library != pace::header_version)
    {
        std::cerr << "built with PACE " << PACE_VERSION_STRING << " headers, linked with " << library.string << '\n';
        return 1;
    }
}
```

## Types

### `version_info`

```cpp
struct version_info
{
    int major = 0;
    int minor = 0;
    int patch = 0;
    std::string_view prerelease{};
    std::string_view string{};

    [[nodiscard]] constexpr int number() const noexcept;

    friend constexpr bool operator==(const version_info&, const version_info&) noexcept = default;
};
```

A release, as `MAJOR.MINOR.PATCH` with an optional pre-release label.

| Member | Meaning |
|:--|:--|
| `major`, `minor`, `patch` | The numeric components |
| `prerelease` | The pre-release label without its leading `-`, such as `beta.3`; empty for a final release |
| `string` | The full version, such as `1.0.0-beta.3` or `1.0.0` |
| `number()` | `major * 1000000 + minor * 1000 + patch`, the value of `PACE_VERSION_NUMBER` |

Two values are equal when every member is equal, the strings compared by content. The strings of the values PACE
returns refer to static storage. `number()` orders releases by major, then minor, then patch; it ignores the
pre-release label, so `1.0.0-beta.3` and `1.0.0` have the same number. Compare `prerelease` or `string` to tell
them apart.

### `header_version`

```cpp
inline constexpr version_info header_version{
    .major = PACE_VERSION_MAJOR,
    .minor = PACE_VERSION_MINOR,
    .patch = PACE_VERSION_PATCH,
    .prerelease = PACE_VERSION_PRERELEASE,
    .string = PACE_VERSION_STRING,
};
```

The version of the headers the current translation unit was compiled with. Usable in constant expressions, for
example in a `static_assert`.

## Functions

### `version`

```cpp
[[nodiscard]] version_info version() noexcept;
```

The version the linked PACE library was built with. It is defined in `pace_runtime`, so it reports the library's
own release, not the headers of the caller. It equals `header_version` unless the program's headers and its library
come from different releases, for example after the package was upgraded without rebuilding everything.

## Macros

```cpp
#define PACE_VERSION_MAJOR 1
#define PACE_VERSION_MINOR 0
#define PACE_VERSION_PATCH 0
#define PACE_VERSION_PRERELEASE "beta.3"
#define PACE_VERSION_STRING "1.0.0-beta.3"
#define PACE_VERSION_NUMBER (PACE_VERSION_MAJOR * 1000000 + PACE_VERSION_MINOR * 1000 + PACE_VERSION_PATCH)
```

The values shown are an example, those of 1.0.0-beta.3. `MAJOR`, `MINOR`, `PATCH` and `NUMBER` are `int`
constant expressions that the preprocessor can evaluate, so `#if PACE_VERSION_NUMBER >= 1001000` selects code for
1.1.0 and newer. `PRERELEASE` and `STRING` are string literals; `PRERELEASE` is `""` for a final release.

## Errors

None: `version()` does not throw and allocates nothing.

## Threads and concurrency

`version()` may be called from any thread at any time, including before any context exists.

## Limits and defaults

| Item | Value |
|:--|:--|
| `minor`, `patch` | 0 to 999, so that `number()` orders releases |
| `version_info{}` | `0.0.0`, empty strings |

## See also

- [Runtime](README.md): the module this header belongs to
- [Build options](../build-options.md#c-named-modules): using PACE as named modules
- [Changelog](../../../CHANGELOG.md): what changed in each release
