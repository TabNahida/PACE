// Blocking IPv4 loopback client shared by the TCP and RFC 6455 echo suites.
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <latch>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace
{
using byte = unsigned char;
using clock_type = std::chrono::steady_clock;
using buffer = std::vector<byte>;

void require(bool value, const char* message)
{
    if (!value)
    {
        throw std::runtime_error(message);
    }
}

struct socket_handle
{
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);

    ~socket_handle()
    {
        if (fd >= 0)
        {
            close(fd);
        }
    }
};

void send_all(int fd, std::span<const byte> data)
{
    while (!data.empty())
    {
        const auto count = send(fd, data.data(), data.size(), 0);
        require(count > 0, "send failed");
        data = data.subspan(static_cast<std::size_t>(count));
    }
}

void read_exact(int fd, std::span<byte> data)
{
    while (!data.empty())
    {
        const auto count = recv(fd, data.data(), data.size(), 0);
        require(count > 0, "response incomplete");
        data = data.subspan(static_cast<std::size_t>(count));
    }
}

std::string base64(std::span<const byte> bytes)
{
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    for (std::size_t i = 0; i < bytes.size(); i += 3)
    {
        const auto left = bytes.size() - i;
        const auto word = static_cast<unsigned>(bytes[i]) << 16
                          | (left > 1 ? static_cast<unsigned>(bytes[i + 1]) << 8 : 0) | (left > 2 ? bytes[i + 2] : 0);
        encoded += alphabet[word >> 18];
        encoded += alphabet[word >> 12 & 63];
        encoded += left > 1 ? alphabet[word >> 6 & 63] : '=';
        encoded += left > 2 ? alphabet[word & 63] : '=';
    }
    return encoded;
}

// RFC 6455 hashes exactly 60 ASCII bytes (base64 nonce plus GUID). The SHA-1
// padding and big-endian bit length therefore always occupy two 64-byte blocks.
std::string accept_key(const std::string& key)
{
    const auto input = key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    require(input.size() == 60, "invalid nonce length");
    std::array<byte, 128> blocks{};
    std::copy(input.begin(), input.end(), blocks.begin());
    blocks[60] = 0x80;
    blocks[126] = 0x01;
    blocks[127] = 0xe0;
    std::array<std::uint32_t, 5> state{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    for (std::size_t offset : {0, 64})
    {
        std::array<std::uint32_t, 80> words{};
        for (std::size_t i = 0; i < 64; ++i)
        {
            words[i / 4] = words[i / 4] << 8 | blocks[offset + i];
        }
        for (std::size_t i = 16; i < words.size(); ++i)
        {
            words[i] = std::rotl(words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16], 1);
        }
        auto [a, b, c, d, e] = state;
        constexpr std::array<std::uint32_t, 4> constants{0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
        for (std::size_t i = 0; i < words.size(); ++i)
        {
            const unsigned round = i / 20;
            auto mix = b ^ c ^ d;
            if (round == 0)
            {
                mix = (b & c) | (~b & d);
            }
            if (round == 2)
            {
                mix = (b & c) | (b & d) | (c & d);
            }
            const auto next = std::rotl(a, 5) + mix + e + constants[round] + words[i];
            e = d;
            d = c;
            c = std::rotl(b, 30);
            b = a;
            a = next;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
    }
    std::array<byte, 20> digest{};
    for (std::size_t i = 0; i < digest.size(); ++i)
    {
        digest[i] = static_cast<byte>(state[i / 4] >> (24 - 8 * (i % 4)));
    }
    return base64(digest);
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

void handshake(int fd, unsigned port)
{
    std::array<byte, 16> nonce{};
    arc4random_buf(nonce.data(), nonce.size());
    const auto key = base64(nonce);
    const auto request =
        "GET / HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port)
        + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Key: " + key
        + "\r\n\r\n";
    send_all(fd, {reinterpret_cast<const byte*>(request.data()), request.size()});
    std::string response;
    while (!response.ends_with("\r\n\r\n"))
    {
        byte ch;
        read_exact(fd, {&ch, 1});
        response.push_back(static_cast<char>(ch));
        require(response.size() < 16384, "oversized handshake");
    }
    require(response.starts_with("HTTP/1.1 101 "), "upgrade status");
    std::map<std::string, std::string> headers;
    auto start = response.find("\r\n") + 2;
    while (start < response.size() - 2)
    {
        auto end = response.find("\r\n", start);
        const auto line = response.substr(start, end - start);
        auto sep = line.find(':');
        require(sep != std::string::npos, "invalid upgrade header");
        auto value = line.substr(sep + 1);
        value.erase(0, value.find_first_not_of(" \t"));
        value.erase(value.find_last_not_of(" \t") + 1);
        headers[lower(line.substr(0, sep))] = value;
        start = end + 2;
    }
    require(
        headers["sec-websocket-accept"] == accept_key(key) && lower(headers["upgrade"]) == "websocket"
            && lower(headers["connection"]) == "upgrade",
        "invalid upgrade response"
    );
}

void ws_exchange(int fd, const buffer& payload, buffer& frame, buffer& received, const std::array<byte, 4>& mask)
{
    const auto size = payload.size();
    frame[0] = 0x82;
    std::size_t header = 2;
    if (size < 126)
    {
        frame[1] = 0x80 | static_cast<byte>(size);
    }
    else
    {
        frame[1] = 0xfe;
        frame[2] = static_cast<byte>(size >> 8);
        frame[3] = static_cast<byte>(size);
        header += 2;
    }
    std::copy(mask.begin(), mask.end(), frame.begin() + header);
    header += 4;
    for (std::size_t i = 0; i < size; ++i)
    {
        frame[header + i] = payload[i] ^ mask[i % 4];
    }
    send_all(fd, std::span(frame).first(header + size));
    std::size_t offset = 0;
    bool first = true;
    for (;;)
    {
        std::array<byte, 2> prefix{};
        read_exact(fd, prefix);
        require((prefix[0] & 0x7f) == (first ? 2 : 0) && !(prefix[1] & 0x80), "invalid server frame");
        first = false;
        std::size_t length = prefix[1];
        if (length == 126)
        {
            std::array<byte, 2> ext{};
            read_exact(fd, ext);
            length = ext[0] * 256u + ext[1];
            require(length >= 126, "noncanonical frame length");
        }
        else
        {
            require(length != 127, "oversized server frame");
        }
        require(length <= size - offset, "oversized echo");
        read_exact(fd, std::span(received).subspan(offset, length));
        offset += length;
        if (prefix[0] & 0x80)
        {
            require(offset == size, "short echo");
            break;
        }
    }
}

void run(bool ws, unsigned port, unsigned connections, unsigned size, unsigned warmup, unsigned requests)
{
    std::latch ready(connections);
    std::latch start(1);
    std::vector<std::jthread> threads;
    std::vector<std::exception_ptr> errors(connections);
    std::vector<clock_type::time_point> finished(connections);
    std::vector<std::vector<double>> samples(connections);
    for (unsigned id = 0; id < connections; ++id)
    {
        threads.emplace_back(
            [&, id]
            {
                bool waiting = true;
                try
                {
                    socket_handle socket;
                    const int enabled = 1;
                    const timeval timeout{5, 0};
                    require(
                        setsockopt(socket.fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) == 0,
                        "TCP_NODELAY"
                    );
                    for (auto opt : {SO_RCVTIMEO, SO_SNDTIMEO})
                    {
                        require(
                            setsockopt(socket.fd, SOL_SOCKET, opt, &timeout, sizeof(timeout)) == 0,
                            "socket timeout"
                        );
                    }
                    sockaddr_in addr{};
                    addr.sin_family = AF_INET;
                    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                    addr.sin_port = htons(static_cast<std::uint16_t>(port));
                    require(
                        connect(socket.fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0,
                        "connect failed"
                    );
                    if (ws)
                    {
                        handshake(socket.fd, port);
                    }
                    std::vector<std::array<byte, 4>> masks;
                    if (ws)
                    {
                        masks.resize(requests + warmup + 1);
                        arc4random_buf(masks.data(), masks.size() * sizeof(masks.front()));
                    }
                    buffer payload(size), frame(size + 8), received(size);
                    for (unsigned i = 0; i < size; ++i)
                    {
                        payload[i] = static_cast<byte>((i * 31 + id * 17) % 251);
                    }
                    samples[id].reserve(requests);
                    for (unsigned i = 0; i < requests + warmup; ++i)
                    {
                        if (i == warmup)
                        {
                            waiting = false;
                            ready.count_down();
                            start.wait();
                        }
                        const auto before = clock_type::now();
                        const std::uint64_t sequence = (static_cast<std::uint64_t>(id) << 48) | i;
                        std::memcpy(payload.data(), &sequence, sizeof(sequence));
                        if (ws)
                        {
                            ws_exchange(socket.fd, payload, frame, received, masks[i]);
                        }
                        else
                        {
                            send_all(socket.fd, payload);
                            read_exact(socket.fd, received);
                        }
                        require(payload == received, "echo payload mismatch");
                        if (i >= warmup)
                        {
                            samples[id].push_back(
                                std::chrono::duration<double, std::micro>(clock_type::now() - before).count()
                            );
                        }
                    }
                    finished[id] = clock_type::now();
                    if (ws)
                    {
                        const auto& mask = masks.back();
                        std::array<byte, 8> close_frame{
                            0x88,
                            0x82,
                            mask[0],
                            mask[1],
                            mask[2],
                            mask[3],
                            static_cast<byte>(0x03 ^ mask[0]),
                            static_cast<byte>(0xe8 ^ mask[1])
                        };
                        send_all(socket.fd, close_frame);
                        std::array<byte, 2> prefix{};
                        read_exact(socket.fd, prefix);
                        require(prefix[0] == 0x88 && prefix[1] <= 125 && prefix[1] != 1, "invalid close reply");
                        std::array<byte, 125> reason{};
                        read_exact(socket.fd, std::span(reason).first(prefix[1]));
                        require(prefix[1] == 0 || (reason[0] == 3 && reason[1] == 232), "abnormal close reply");
                        // Some servers drain input after sending Close. Release our write half,
                        // then let the server finish its TCP shutdown before this socket is destroyed.
                        shutdown(socket.fd, SHUT_WR);
                        byte extra{};
                        require(recv(socket.fd, &extra, 1, 0) == 0, "expected EOF after close");
                    }
                }
                catch (...)
                {
                    errors[id] = std::current_exception();
                    if (waiting)
                    {
                        ready.count_down();
                    }
                }
            }
        );
    }
    ready.wait();
    const auto begin = clock_type::now();
    start.count_down();
    threads.clear();
    std::vector<double> all;
    for (unsigned id = 0; id < connections; ++id)
    {
        if (errors[id])
        {
            std::rethrow_exception(errors[id]);
        }
        all.insert(all.end(), samples[id].begin(), samples[id].end());
    }
    const auto elapsed =
        std::chrono::duration<double>(*std::max_element(finished.begin(), finished.end()) - begin).count();
    std::sort(all.begin(), all.end());
    std::cout.precision(12);
    std::cout << "{\"requests\":" << all.size() << ",\"seconds\":" << elapsed
              << ",\"p50_us\":" << all[(all.size() + 1) / 2 - 1]
              << ",\"p99_us\":" << all[(all.size() * 99 + 99) / 100 - 1] << ",\"validated\":true}\n";
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        require(argc == 7, "use tcp|ws PORT CONNECTIONS SIZE WARMUP REQUESTS");
        const auto number = [](const char* arg, unsigned low, unsigned high)
        {
            std::size_t parsed = 0;
            const auto n = std::stoul(arg, &parsed);
            require(parsed == std::strlen(arg) && low <= n && n <= high, "out-of-range argument");
            return static_cast<unsigned>(n);
        };
        std::signal(SIGPIPE, SIG_IGN);
        const std::string mode(argv[1]);
        require(mode == "ws" || mode == "tcp", "unknown protocol");
        run(mode == "ws",
            number(argv[2], 1, 65535),
            number(argv[3], 1, 8),
            number(argv[4], 8, 65535),
            number(argv[5], 0, 10000),
            number(argv[6], 1, 100000));
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
