// WebTransport over HTTP/3: the session capsules (WT_CLOSE_SESSION, WT_DRAIN_SESSION, flow control), the
// establishment fields, the error code mapping, and the HTTP/3 engine's recognition of WebTransport streams.
#include "http3/native.hpp"
#include "webtransport/capsule.hpp"
#include "webtransport/fields.hpp"

#include <cstdlib>

namespace
{
using namespace pace;

struct events
{
    void on_headers(http3::wire::stream_id, http::header_map&&, bool)
    {
    }

    std::size_t on_data(http3::wire::stream_id, std::string_view data)
    {
        return data.size();
    }

    void on_end_stream(http3::wire::stream_id)
    {
    }

    void on_output_consumed(http3::wire::stream_id, std::size_t)
    {
    }

    void on_reset(http3::wire::stream_id, std::uint64_t)
    {
    }

    void on_goaway(http3::wire::stream_id)
    {
    }

    void on_credit(http3::wire::stream_id, std::size_t)
    {
    }

    void on_webtransport_stream(http3::wire::stream_id, std::uint64_t session, std::string_view, bool)
    {
        if (session & 3U)
        {
            std::abort(); // the engine must reject session IDs of other stream kinds
        }
    }

    http3::wire::body_chunk provide(http3::wire::stream_id)
    {
        return {{}, nullptr, true};
    }
};

void check_capsule(std::uint64_t type, const std::string& value)
{
    namespace wire = webtransport::wire;
    if (type == wire::close_session)
    {
        if (const auto parsed = wire::parse_close(value))
        {
            if (wire::encode_close(parsed->code, parsed->message) != value)
            {
                std::abort();
            }
        }
    }
    else if (type != wire::drain_session && type != http::datagram_capsule)
    {
        // A varint may be longer than needed, so compare decoded values.
        if (const auto limit = wire::parse_limit(type, value);
            limit && wire::parse_limit(type, wire::encode_limit(*limit)) != limit)
        {
            std::abort();
        }
    }
}

// Feeds the input to a WebTransport server engine on a peer stream, in pieces sized by the input.
void read_stream(http3::wire::stream_id id, std::string_view bytes)
{
    events calls;
    http3::wire::engine<events> engine(true, {}, calls);
    engine.enable_webtransport();
    engine.bind({3, 7, 11});
    try
    {
        while (!bytes.empty())
        {
            const auto count = std::min(bytes.size(), std::size_t{1} + (static_cast<unsigned char>(bytes[0]) & 15U));
            (void)engine.read(id, bytes.substr(0, count), count == bytes.size());
            bytes.remove_prefix(count);
        }
    }
    catch (const http::protocol_error&) // NOLINT(bugprone-empty-catch): malformed input fails the connection
    {
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size)
{
    std::string_view bytes(reinterpret_cast<const char*>(data), size);
    if (bytes.empty())
    {
        return 0;
    }
    const auto mode = static_cast<unsigned char>(bytes.front()) % 4;
    bytes.remove_prefix(1);
    switch (mode)
    {
        case 0:
        {
            http::capsule_parser parser;
            parser.accept(webtransport::wire::session_capsule);
            try
            {
                parser.feed(bytes, check_capsule);
                parser.finish();
            }
            catch (const http::protocol_error&) // NOLINT(bugprone-empty-catch): truncated or oversized capsules
            {
            }
            break;
        }
        case 1:
        {
            if (const auto list = webtransport::fields::parse_string_list(bytes))
            {
                const auto again = webtransport::fields::parse_string_list(webtransport::fields::serialize_list(*list));
                if (again != list)
                {
                    std::abort();
                }
            }
            (void)webtransport::fields::parse_string_item(bytes);
            (void)webtransport::fields::same_origin(bytes, "localhost:443");
            std::uint64_t code = 0;
            for (std::size_t i = 0; i < std::min<std::size_t>(bytes.size(), 8); ++i)
            {
                code = (code << 8) | static_cast<unsigned char>(bytes[i]);
            }
            if (const auto mapped = webtransport::wire::from_http3_error(code);
                mapped && webtransport::wire::to_http3_error(*mapped) != code)
            {
                std::abort();
            }
            break;
        }
        case 2:
            read_stream(0, bytes);
            break;
        default:
            read_stream(2, bytes);
            break;
    }
    return 0;
}
