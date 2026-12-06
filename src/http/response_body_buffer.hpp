#pragma once

#include <string>

namespace pace::http
{
// A completed HTTP/1 write can return its allocation to the next buffered
// producer on the same worker. Suspended writes keep exclusive ownership.
struct response_body_buffer
{
    static constexpr std::size_t maximum = 16384;

    static void acquire(std::string& body, std::size_t size)
    {
        if (size > body.capacity() && size <= maximum && spare().capacity() >= size)
        {
            body.swap(spare());
        }
    }

    static void release(std::string& body)
    {
        if (body.capacity() <= maximum && body.capacity() > spare().capacity())
        {
            body.clear();
            body.swap(spare());
        }
    }

private:
    static std::string& spare()
    {
        thread_local std::string buffer;
        return buffer;
    }
};
} // namespace pace::http
