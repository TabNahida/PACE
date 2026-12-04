#include <pace/runtime/run.hpp>
#include "http/field_compression.hpp"
#ifdef PACE_HAS_HTTP1
#include <pace/http/header_map.hpp>

namespace pace::http1::header_scan
{
void parse_fields(http::header_map&, std::string_view, std::size_t);
} // namespace pace::http1::header_scan
#endif
#include "quic/native/wire.hpp"
#include "tls/record.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
using namespace std::string_view_literals;
using namespace pace;
using clock_type = std::chrono::steady_clock;

template <class Work>
void measure(std::string_view name, std::size_t size, Work work)
{
    constexpr unsigned warmup = 2048;
    constexpr unsigned iterations = 65536;
    std::size_t checksum = 0;
    for (unsigned i = 0; i < warmup; ++i)
    {
        checksum += work(i);
    }
    const auto start = clock_type::now();
    for (unsigned i = warmup; i < warmup + iterations; ++i)
    {
        checksum += work(i);
    }
    const auto elapsed = std::chrono::duration<double, std::nano>(clock_type::now() - start).count();
    std::cout << name << ',' << size << ',' << iterations << ',' << elapsed / iterations << ',' << checksum << '\n';
}

#ifdef PACE_HAS_HTTP1
void http_headers()
{
    const std::string small = "Host: localhost\r\nAccept: */*\r\n";
    const std::string typical =
        small
        + "Connection: keep-alive\r\n"
          "User-Agent: Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Safari/537.36\r\n"
          "Accept-Encoding: gzip, deflate, br\r\nAccept-Language: en-US,en;q=0.9\r\n"
          "Cache-Control: no-cache\r\nCookie: session=abcdefghijklmnopqrstuvwxyz0123456789\r\n";
    auto many = typical;
    for (unsigned i = 0; i < 56; ++i)
    {
        many += "X-Benchmark-" + std::to_string(i) + ": abcdefghijklmnopqrstuvwxyz0123456789\r\n";
    }
    for (const auto& [count, text] : {std::pair{2U, small}, {8U, typical}, {64U, many}})
    {
        measure(
            "http1-fields",
            count,
            [&](unsigned)
            {
                http::header_map fields;
                http1::header_scan::parse_fields(fields, text, count);
                if (fields.size() != count)
                {
                    throw std::runtime_error("wrong number of HTTP/1 fields");
                }
                return fields.back().value.size();
            }
        );
    }
}
#endif

task<unsigned> task_chain(unsigned depth, unsigned value)
{
    if (depth == 0)
    {
        co_return value;
    }
    co_return co_await task_chain(depth - 1, value);
}

task<void> measure_tasks()
{
    constexpr unsigned iterations = 262144;
    constexpr unsigned warmup = 2048;
    for (const unsigned depth : {1, 4})
    {
        std::size_t checksum = 0;
        for (unsigned i = 0; i < warmup; ++i)
        {
            checksum += co_await task_chain(depth, i);
        }
        const auto start = clock_type::now();
        for (unsigned i = warmup; i < warmup + iterations; ++i)
        {
            checksum += co_await task_chain(depth, i);
        }
        const auto elapsed = std::chrono::duration<double, std::nano>(clock_type::now() - start).count();
        std::cout << "in-context-task-chain," << depth << ',' << iterations << ',' << elapsed / iterations << ','
                  << checksum << '\n';
    }
}

void huffman()
{
    using namespace http::compression;
    constexpr auto token = "accept-encoding"sv;
    constexpr auto user_agent =
        "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 Chrome/138.0.0.0 Safari/537.36"sv;
    const auto cookie = std::string(32, 'a') + "=YWFhYWFhYWFhYWFh; session=" + std::string(240, '0');
    for (const auto value : {token, user_agent, std::string_view(cookie)})
    {
        std::string field;
        write_string(field, value);
        if (!(field.front() & 0x80))
        {
            throw std::runtime_error("the field was not Huffman encoded");
        }
        std::string_view coded = field;
        std::uint64_t encoded_size{};
        if (read_integer(coded, 7, encoded_size) != parse_result::complete || encoded_size != coded.size())
        {
            throw std::runtime_error("wrong encoded field size");
        }
        std::string decoded;
        decoded.reserve(value.size());
        std::size_t size{};
        if (decode_huffman(coded, &decoded, size, 4096) != string_error::none || decoded != value)
        {
            throw std::runtime_error("Huffman round trip failed");
        }
        measure(
            "huffman-decode",
            value.size(),
            [&](unsigned)
            {
                decoded.clear();
                std::size_t length{};
                if (decode_huffman(coded, &decoded, length, 4096) != string_error::none)
                {
                    throw std::runtime_error("Huffman decoding failed");
                }
                return length + static_cast<unsigned char>(decoded.front());
            }
        );
        measure(
            "huffman-count",
            value.size(),
            [&](unsigned)
            {
                std::size_t length{};
                if (decode_huffman(coded, nullptr, length, 4096) != string_error::none)
                {
                    throw std::runtime_error("Huffman counting failed");
                }
                return length;
            }
        );
    }
}

void tls_records(crypto::cipher cipher, std::string_view name)
{
    std::array<std::byte, 32> secret{};
    auto seal = tls::record_protection::tls13(cipher, crypto::direction::encrypt, secret);
    auto open = tls::record_protection::tls13(cipher, crypto::direction::decrypt, secret);
    for (const std::size_t size : {64, 1024, 16384})
    {
        std::vector<std::byte> input(size, std::byte{0xf5});
        measure(
            name,
            size,
            [&](unsigned)
            {
                auto record = seal.seal(tls::content_type::application, input);
                auto plain = open.open(record);
                if (plain.type != tls::content_type::application || plain.payload.size() != size)
                {
                    throw std::runtime_error("TLS record round trip failed");
                }
                return std::to_integer<unsigned>(plain.payload.front())
                       + std::to_integer<unsigned>(plain.payload.back());
            }
        );
    }
}

void quic_packets()
{
    std::array<std::byte, 32> secret{};
    using namespace quic::wire;
    for (const unsigned count : {1, 3})
    {
        constexpr std::size_t offset = 9;
        protection seal(v1, crypto::cipher::aes_128_gcm, crypto::direction::encrypt, secret, secret);
        protection open(v1, crypto::cipher::aes_128_gcm, crypto::direction::decrypt, secret, secret);
        buffer data(count == 1 ? 1152 : 384, std::byte{0xec});
        measure(
            "quic-aes128-seal-open",
            count,
            [&](unsigned datagram)
            {
                std::size_t checksum = 0;
                for (unsigned i = 0; i < count; ++i)
                {
                    const auto number = datagram * count + i;
                    buffer header(offset + 4);
                    header[0] = std::byte{0x43};
                    for (unsigned octet = 0; octet < 4; ++octet)
                    {
                        header[offset + 3 - octet] = static_cast<std::byte>(number >> (octet * 8));
                    }
                    auto packet = seal.seal(std::move(header), data, number);
                    auto plain = open.open(packet, offset, number);
                    if (!plain || plain->number != number || plain->payload.size() != data.size())
                    {
                        throw std::runtime_error("QUIC packet round trip failed");
                    }
                    checksum += std::to_integer<std::size_t>(plain->payload.front())
                                + std::to_integer<std::size_t>(plain->payload.back());
                }
                return checksum;
            }
        );
    }
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        const std::string_view suite = argc > 1 ? argv[1] : "all";
        std::cout << "operation,size,iterations,ns_per_operation,checksum\n";
#ifdef PACE_HAS_HTTP1
        if (suite == "all" || suite == "http1")
        {
            http_headers();
        }
#endif
        if (suite == "all" || suite == "runtime")
        {
            pace::run([](pace::io_context&) { return measure_tasks(); });
        }
        if (suite == "all" || suite == "huffman")
        {
            huffman();
        }
        if (suite == "all" || suite == "crypto")
        {
            tls_records(crypto::cipher::aes_128_gcm, "tls-aes128-seal-open");
            tls_records(crypto::cipher::chacha20_poly1305, "tls-chacha20-seal-open");
            quic_packets();
        }
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
