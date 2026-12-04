<!-- source-hash: 9cf9668fb229 -->
# 版本

[English](version.md) · [运行时](README.zh.md)

## 概述

PACE 的版本：编译期以宏和常量提供，运行期由库返回，程序可以据此确认自己按哪个版本编译、又链接了哪个版本。

| 头文件 | 包 config |
|:--|:--|
| `<pace/version.hpp>`（也可用 `<pace/runtime.hpp>`） | 始终包含 |

`version()` 定义在运行时库（`pace_runtime`）中，该库也负责安装这个头文件。

使用 C++ 命名模块时，`import pace.runtime;` 导出 `version_info`、`header_version` 和 `version()`。模块不能导出宏：
导入 PACE 又需要 `PACE_VERSION_*` 的程序还要包含 `<pace/version.hpp>`，并放在 import 之前。

## 概要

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

## 类型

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

一个版本，形如 `MAJOR.MINOR.PATCH`，可带预发布标签。

| 成员 | 含义 |
|:--|:--|
| `major`、`minor`、`patch` | 各数字部分 |
| `prerelease` | 不含开头 `-` 的预发布标签，例如 `beta.3`；正式版为空 |
| `string` | 完整版本，例如 `1.0.0-beta.3` 或 `1.0.0` |
| `number()` | `major * 1000000 + minor * 1000 + patch`，即 `PACE_VERSION_NUMBER` 的值 |

所有成员都相等时两个值相等，字符串按内容比较。PACE 返回的值中的字符串指向静态存储。`number()` 先按主版本、
再按次版本、最后按修订号排序；它不含预发布标签，因此 `1.0.0-beta.3` 和 `1.0.0` 的数值相同。要区分二者，
请比较 `prerelease` 或 `string`。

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

当前翻译单元编译时所用头文件的版本。可用于常量表达式，例如 `static_assert`。

## 函数

### `version`

```cpp
[[nodiscard]] version_info version() noexcept;
```

所链接的 PACE 库构建时的版本。它定义在 `pace_runtime` 中，因此报告的是库自身的版本，而不是调用方头文件的版本。
除非程序的头文件和库来自不同的版本（例如升级了包却没有全部重新构建），它都等于 `header_version`。

## 宏

```cpp
#define PACE_VERSION_MAJOR 1
#define PACE_VERSION_MINOR 0
#define PACE_VERSION_PATCH 0
#define PACE_VERSION_PRERELEASE "beta.3"
#define PACE_VERSION_STRING "1.0.0-beta.3"
#define PACE_VERSION_NUMBER (PACE_VERSION_MAJOR * 1000000 + PACE_VERSION_MINOR * 1000 + PACE_VERSION_PATCH)
```

上面的值只是示例，取自 1.0.0-beta.3。`MAJOR`、`MINOR`、`PATCH` 和 `NUMBER` 是预处理器能求值的 `int`
常量表达式，因此 `#if PACE_VERSION_NUMBER >= 1001000` 选择适用于 1.1.0 及更新版本的代码。`PRERELEASE` 和
`STRING` 是字符串字面量；正式版的 `PRERELEASE` 为 `""`。

## 错误

无：`version()` 不抛出异常，也不分配内存。

## 线程与并发

`version()` 可以在任何线程、任何时候调用，包括还没有任何 context 的时候。

## 限制与默认值

| 项目 | 值 |
|:--|:--|
| `minor`、`patch` | 0 到 999，`number()` 才能正确排序 |
| `version_info{}` | `0.0.0`，字符串为空 |

## 参见

- [运行时](README.zh.md)：本头文件所属的模块
- [构建选项](../build-options.zh.md#c-命名模块)：以命名模块使用 PACE
- [更新日志](../../../CHANGELOG.md)：每个版本的变化
