#pragma once
#include <pace/crypto/provider.hpp>
#include "crypto/bytes.hpp"

namespace pace::crypto
{
class cleanse
{
public:
    explicit cleanse(std::span<std::byte> data)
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
    std::span<std::byte> data_;
};
} // namespace pace::crypto
