#pragma once
#include <pace/crypto/provider.hpp>

namespace pace::crypto
{
class cleanse
{
public:
    explicit cleanse(std::span<std::uint8_t> data)
        : data_(data)
    {
    }

    ~cleanse()
    {
        erase(data_);
    }

    cleanse(const cleanse&) = delete;
    cleanse& operator=(const cleanse&) = delete;

private:
    std::span<std::uint8_t> data_;
};
} // namespace pace::crypto
