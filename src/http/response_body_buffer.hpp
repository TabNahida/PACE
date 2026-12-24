#pragma once

#include <string>

namespace pace::http
{
// A completed HTTP/1 write can return its allocation to the next buffered
// producer on the same worker. Suspended writes keep exclusive ownership.
struct response_body_buffer
{
    static constexpr std::size_t maximum = 65536;

    static void acquire(std::string& body, std::size_t size)
    {
        if (take(body, size))
        {
            body.clear();
        }
    }

    // Only for a private destination that will be completely overwritten before
    // publication. Keeping its size avoids clearing the entire receive window.
    static void prepare_overwrite(std::string& body, std::size_t size)
    {
        take(body, size);
        body.resize(size);
    }

    static void release(std::string& body)
    {
        if (body.capacity() <= maximum && body.capacity() > spare().capacity())
        {
            body.swap(spare());
            body.clear();
        }
    }

private:
    static bool take(std::string& body, std::size_t size)
    {
        if (size > body.capacity() && size <= maximum && spare().capacity() >= size)
        {
            body.swap(spare());
            return true;
        }
        return false;
    }

    static std::string& spare()
    {
        thread_local std::string buffer;
        return buffer;
    }
};
} // namespace pace::http
