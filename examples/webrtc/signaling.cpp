// One browser on this host. See README.md for the local page and test boundaries.
#include <pace/crypto/primitives.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/webrtc.hpp>
#include <pace/websocket.hpp>

#include <array>
#include <charconv>
#include <iostream>

namespace
{
using namespace std::chrono_literals;
namespace rtc = pace::webrtc;
using pace::task;

task<std::string> text(pace::websocket::stream& ws)
{
    auto message = co_await ws.receive();
    if (!message || !std::holds_alternative<std::string>(message->payload))
    {
        throw std::runtime_error("expected signaling text");
    }
    co_return std::get<std::string>(std::move(message->payload));
}

task<void> check_channel(rtc::data_channel channel)
{
    std::vector<std::byte> file(65536);
    for (std::size_t i = 0; i < file.size(); ++i)
    {
        file[i] = std::byte(i * 31 + 7);
    }
    co_await channel.send_text("PACE ✓");
    co_await channel.send_text("");
    co_await channel.send_binary({});
    co_await channel.send_binary(file);
    for (auto& b : file)
    {
        b ^= std::byte{0xff};
    }
    const std::array<rtc::channel_message, 4>
        expected{std::string("browser ✓"), std::string{}, std::vector<std::byte>{}, std::move(file)};
    for (const auto& item : expected)
    {
        if (co_await channel.receive() != item)
        {
            throw std::runtime_error("DataChannel message mismatch");
        }
    }
    std::cout << "verified " << channel.label() << " id=" << channel.id() << " binary=65536" << std::endl;
}

task<void> exchange(pace::websocket::stream& ws, std::string address)
{
    const auto mode = co_await text(ws);
    if (mode != "browser-offer" && mode != "pace-offer")
    {
        throw std::invalid_argument("expected an offer direction");
    }
    const bool offer = mode == "pace-offer";
    pace::udp::socket socket(pace::this_context(), {address, 0});
    const auto base = socket.local_endpoint();
    auto local = co_await rtc::gather(socket);
    auto identity = pace::crypto::credentials::self_signed_p256();
    rtc::data_description data{
        local.ice,
        "0",
        rtc::certificate_fingerprint(identity->chain().front()),
        offer ? "actpass" : "active",
        5000
    };
    if (offer)
    {
        co_await ws.send_text("offer\n" + rtc::format_gathered(data, local));
    }
    rtc::remote_session remote;
    remote.set_description(co_await text(ws));
    const auto& peer = *remote.description();
    if (peer.setup != (offer ? "active" : "actpass") || (offer && peer.mid != data.mid))
    {
        throw std::runtime_error("unexpected SDP setup role or mid");
    }

    // Some browsers only start responding to mDNS after they have a remote description.
    if (!offer)
    {
        data.mid = peer.mid;
        co_await ws.send_text("answer\n" + rtc::format_gathered(data, local));
    }
    rtc::remote_candidates feed(peer.ice);
    unsigned lookups = 0, resolved = 0;
    for (auto item : remote.candidates())
    {
        if (item.type != "host")
        {
            continue;
        }
        if (item.address.ends_with(".local"))
        {
            if (lookups == 4)
            {
                continue;
            }
            ++lookups;
            try
            {
                auto result = co_await rtc::resolve_mdns(item, base, 1500ms);
                if (!result)
                {
                    continue;
                }
                item = std::move(*result);
                ++resolved;
            }
            catch (const std::system_error& e)
            {
                if (e.code() == std::errc::operation_canceled || e.code() == std::errc::timed_out)
                {
                    throw;
                }
                std::cerr << "mDNS unavailable: " << e.what() << '\n';
                continue;
            }
        }
        // Never dial a different machine based on browser-supplied signaling.
        if (item.address == base.address)
        {
            feed.add(std::move(item));
        }
    }
    // A browser can still initiate a verified peer-reflexive check if its
    // privacy hostname has no usable answer. Do not send it to unicast DNS.
    const auto role = offer ? rtc::ice_role::controlling : rtc::ice_role::controlled;
    auto session = co_await rtc::open_udp(std::move(socket), local, feed, role, 8s);
    if (session.pair().remote.address != base.address)
    {
        throw std::runtime_error("only same-host peers are supported");
    }
    const std::string selected = "selected " + session.pair().local.type + "/" + session.pair().remote.type
                                 + " mdns=" + std::to_string(resolved) + "/" + std::to_string(lookups);
    std::cout << pace::to_string(pace::this_context().backend()) << " " << selected << std::endl;
    co_await ws.send_text(selected);
    co_await pace::with_task_group(
        [&](pace::task_group& tasks) -> task<void>
        {
            auto run = tasks.spawn(session.run());
            auto secure = co_await rtc::open_dtls(session, identity, data, peer, 10s);
            const auto status = std::string("DTLS verified role=") + (secure.active() ? "active" : "passive");
            std::cout << status << std::endl;
            co_await ws.send_text(status);
            rtc::sctp_association association(secure, data, peer);
            co_await pace::with_task_group(
                [&](pace::task_group& channels) -> task<void>
                {
                    auto pump = channels.spawn(association.run());
                    auto outgoing = co_await association.open("pace", "check");
                    auto incoming = co_await association.accept();
                    if (!incoming || incoming->label() != "browser" || incoming->protocol() != "check"
                        || outgoing.id() % 2 != (secure.active() ? 0 : 1) || incoming->id() % 2 == outgoing.id() % 2)
                    {
                        throw std::runtime_error("unexpected DCEP stream");
                    }
                    std::cout << "DCEP opened" << std::endl;
                    co_await ws.send_text("DCEP opened");
                    (void)co_await ws.close_gracefully(1000, "DataChannels ready", 1s);
                    auto other = channels.spawn(check_channel(*incoming));
                    co_await check_channel(outgoing);
                    co_await std::move(other);
                    co_await outgoing.close();
                    auto again = co_await association.open("reopened", "check");
                    co_await again.send_text("file");
                    auto message = co_await again.receive();
                    if (!message || !std::holds_alternative<std::vector<std::byte>>(*message))
                    {
                        throw std::runtime_error("expected a binary file");
                    }
                    const auto& file = std::get<std::vector<std::byte>>(*message);
                    std::string digest = "file bytes=" + std::to_string(file.size()) + " sha256=";
                    constexpr std::string_view hex = "0123456789abcdef";
                    for (auto byte : pace::crypto::digest(pace::crypto::hash::sha256, file))
                    {
                        const auto n = std::to_integer<unsigned>(byte);
                        digest += hex[n >> 4];
                        digest += hex[n & 15];
                    }
                    std::cout << digest << std::endl;
                    co_await again.send_text(digest);
                    if (co_await again.receive() != rtc::channel_message(std::string("confirmed")))
                    {
                        throw std::runtime_error("reopened channel failed");
                    }
                    std::cout << "DataChannel passed reopened=" << again.id()
                              << " retransmissions=" << association.stats().retransmissions << std::endl;
                    association.stop();
                    co_await std::move(pump);
                }
            );
            co_await secure.close();
            session.close();
            co_await std::move(run);
        }
    );
}

task<void> serve(std::string address, std::uint16_t http_port)
{
    auto listener = pace::tcp::listen({"127.0.0.1", 0});
    const auto host = "127.0.0.1:" + std::to_string(listener.local_endpoint().port);
    const auto origin = "http://127.0.0.1:" + std::to_string(http_port);
    std::array<std::byte, 16> random{};
    pace::crypto::random_bytes(random);
    std::string path = "/ice/";
    for (auto b : random)
    {
        const auto n = std::to_integer<unsigned>(b);
        path += "0123456789abcdef"[n >> 4];
        path += "0123456789abcdef"[n & 15];
    }
    std::cout << origin << "/#" << host << path << std::endl;
    auto transport = co_await listener.accept();
    listener.close();
    auto authorize = [&](const pace::websocket::upgrade_request& req)
    { return req.host == host && req.origin == origin && req.target == path; };
    pace::websocket::limits limits;
    limits.max_message_bytes = 65536;
    auto ws = co_await pace::with_deadline(
        pace::deadline::after(5s),
        pace::websocket::accept(std::move(transport), {}, authorize, limits)
    );
    co_await pace::with_deadline(pace::deadline::after(30s), exchange(ws, std::move(address)));
}
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc > 3)
        {
            throw std::invalid_argument("usage: webrtc_signaling [local-ipv4 [page-port]]");
        }
        std::uint16_t port = 8000;
        if (argc == 3)
        {
            const std::string_view arg(argv[2]);
            const auto [end, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), port);
            if (ec != std::errc{} || end != arg.data() + arg.size() || !port)
            {
                throw std::invalid_argument("invalid page port");
            }
        }
        pace::run(serve(argc > 1 ? argv[1] : "127.0.0.1", port));
    }
    catch (const std::exception& e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
