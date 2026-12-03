#pragma once

#include <pace/http/body.hpp>

namespace pace::http
{
struct body_writer_access
{
    static auto& buffered_sender(body_writer& writer)
    {
        return writer.send_buffered_;
    }
};
} // namespace pace::http
