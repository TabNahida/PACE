// One browser on this host. See README.md for the local page and test boundaries.
#include <pace/crypto/primitives.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include <pace/webrtc.hpp>
#include <pace/websocket.hpp>

#include <array>
#include <charconv>
#include <cstdlib>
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

// Optional interop checks. Negotiate each additional DCEP type in both
// directions and echo one multi-fragment message per channel.
task<void> check_profiles(pace::websocket::stream& ws, rtc::sctp_association& association)
{
    if (!association.stats().partial_reliability)
    {
        throw std::runtime_error("peer did not offer PR-SCTP");
    }
    const std::array<rtc::data_channel_options, 5> modes{{
        {.ordered = false},
        {.max_retransmits = 2},
        {.ordered = false, .max_retransmits = 0},
        {.max_packet_lifetime = 3000ms},
        {.ordered = false, .max_packet_lifetime = 3000ms},
    }};
    for (std::size_t index = 0; index < modes.size(); ++index)
    {
        const auto suffix = std::to_string(index);
        co_await ws.send_text("profile " + suffix);
        auto incoming = co_await association.accept();
        if (!incoming || incoming->options() != modes[index] || incoming->label() != "browser-" + suffix
            || incoming->protocol() != "delivery")
        {
            throw std::runtime_error("unexpected browser delivery policy");
        }
        auto outgoing = co_await association.open("pace-" + suffix, "delivery", modes[index]);
        for (auto* channel : {&outgoing, &*incoming})
        {
            std::vector<std::byte> block(4097, std::byte(index + 1));
            co_await channel->send_binary(block);
            block.back() = std::byte{0x7f};
            if (co_await channel->receive() != rtc::channel_message(block))
            {
                throw std::runtime_error("partial delivery echo mismatch");
            }
        }
        std::cout << "profile " << suffix << " verified" << std::endl;
    }
}

// The Linux integration harness passes an already-bound socket from the
// other NAT namespace. WebSocket signaling stays on the browser's loopback.
pace::udp::socket open_socket(const std::string& address, const char* inherited)
{
#ifdef __linux__
    if (inherited)
    {
        int fd = -1;
        std::string_view input(inherited);
        const auto [end, ec] = std::from_chars(input.data(), input.data() + input.size(), fd);
        if (ec != std::errc{} || end != input.data() + input.size() || fd < 3)
        {
            throw std::invalid_argument("invalid lab socket");
        }
        auto socket = pace::udp::socket::adopt(pace::this_context(), fd);
        if (socket.local_endpoint().address != "10.12.0.2")
        {
            throw std::invalid_argument("invalid lab address");
        }
        return socket;
    }
#else
    if (inherited)
    {
        throw std::invalid_argument("lab requires Linux");
    }
#endif
    return pace::udp::socket(pace::this_context(), {address, 0});
}

task<void> exchange(pace::websocket::stream& ws, std::string address)
{
    const auto mode = co_await text(ws);
    if (mode != "browser-offer" && mode != "pace-offer")
    {
        throw std::invalid_argument("expected an offer direction");
    }
    const bool offer = mode == "pace-offer";
    const char* lab = std::getenv("PACE_WEBRTC_LAB_FD");
    const auto* backup = lab ? std::getenv("PACE_WEBRTC_BACKUP_FD") : nullptr;
    const bool relay = lab && !backup && std::getenv("PACE_WEBRTC_LAB_RELAY");
    auto socket = open_socket(address, lab);
    const auto base = socket.local_endpoint();
    const std::string allowed = lab ? "192.0.2.2" : base.address;
    const pace::udp::endpoint server{"192.0.2.1", 3478};
    std::optional<rtc::turn_allocation> allocation;
    pace::p2p::description local;
    if (relay)
    {
        rtc::turn_server config{server, "pace", "lab-only"};
        allocation.emplace(co_await rtc::allocate_turn(std::move(socket), std::move(config)));
        local = allocation->local();
    }
    else
    {
        std::vector<pace::udp::endpoint> servers;
        if (lab)
        {
            servers.push_back(server);
        }
        local = co_await rtc::gather(socket, servers);
        if (lab && local.candidates.size() != 2)
        {
            throw std::runtime_error("missing reflexive mapping");
        }
    }
    if (backup)
    {
        auto other = open_socket(address, backup);
        rtc::turn_server config{server, "pace", "lab-only"};
        allocation.emplace(co_await rtc::allocate_turn(std::move(other), std::move(config)));
        local = rtc::with_relay(std::move(local), *allocation);
    }
    auto identity = pace::crypto::credentials::self_signed_p256();
    rtc::data_description data{
        local.ice,
        "0",
        rtc::certificate_fingerprint(identity->chain().front()),
        offer ? "actpass" : "active",
        5000
    };
    pace::crypto::random_bytes(std::as_writable_bytes(std::span(&data.session_id, 1)));
    data.session_id >>= 1;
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
    auto authorized = remote.peer();
    authorized.candidates.clear();
    unsigned lookups = 0, resolved = 0;
    for (auto item : remote.candidates())
    {
        if (item.type != (lab ? "srflx" : "host"))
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
        if (item.address == allowed)
        {
            authorized.candidates.push_back(item);
            feed.add(std::move(item));
        }
    }
    // A browser can still initiate a verified peer-reflexive check if its
    // privacy hostname has no usable answer. Do not send it to unicast DNS.
    const auto role = offer ? rtc::ice_role::controlling : rtc::ice_role::controlled;
    auto nomination = [&]
    {
        if (backup)
        {
            return rtc::open_ice(std::move(socket), local, std::move(*allocation), authorized, role);
        }
        if (relay)
        {
            return rtc::open_turn(std::move(*allocation), authorized, role, 8s);
        }
        return rtc::open_udp(std::move(socket), local, feed, role, 8s);
    }();
    auto session = co_await std::move(nomination);
    if (session.pair().remote.address != allowed)
    {
        throw std::runtime_error("unexpected peer address");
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
                    if (std::getenv("PACE_WEBRTC_PROFILES"))
                    {
                        co_await check_profiles(ws, association);
                    }
                    if (!offer && std::getenv("PACE_WEBRTC_RESTART"))
                    {
                        co_await ws.send_text("restart");
                        auto next = remote.restart(co_await text(ws));
                        auto fresh = open_socket(address, lab ? std::getenv("PACE_WEBRTC_NEXT_FD") : nullptr);
                        pace::p2p::description gathered;
                        if (lab)
                        {
                            rtc::turn_server config{server, "pace", "lab-only"};
                            allocation.emplace(co_await rtc::allocate_turn(std::move(fresh), std::move(config)));
                            gathered = allocation->local();
                        }
                        else
                        {
                            gathered = co_await rtc::gather(fresh);
                        }
                        ++data.session_version;
                        co_await ws.send_text("answer\n" + rtc::format_gathered(data, gathered));
                        rtc::remote_candidates candidates(next.description()->ice);
                        pace::p2p::description targets{next.description()->ice, {}};
                        for (auto item : next.candidates())
                        {
                            if (item.type == (lab ? "srflx" : "host") && item.address == allowed)
                            {
                                targets.candidates.push_back(item);
                                candidates.add(std::move(item));
                            }
                        }
                        auto switching = lab ? rtc::open_turn(std::move(*allocation), targets, role, 19s)
                                             : rtc::open_udp(std::move(fresh), gathered, candidates, role, 8s);
                        auto replacement = co_await std::move(switching);
                        if (replacement.pair().remote.address != allowed)
                        {
                            throw std::runtime_error("unexpected restart peer");
                        }
                        co_await session.restart(std::move(replacement));
                        std::cout << "ICE restarted " << session.pair().local.type << std::endl;
                    }
                    if (relay && !offer)
                    {
                        const bool long_run = std::getenv("PACE_WEBRTC_PERMISSION_CYCLE");
                        co_await pace::this_context().sleep_for(long_run ? 305s : 6500ms);
                        if (long_run)
                        {
                            std::cout << "TURN permission cycle completed" << std::endl;
                        }
                    }
                    (void)co_await ws.close_gracefully(1000, "DataChannels ready", 1s);
                    auto other = channels.spawn(check_channel(*incoming));
                    co_await check_channel(outgoing);
                    co_await std::move(other);
                    co_await outgoing.close();
                    if (co_await incoming->receive() != rtc::channel_message(std::string("closed")))
                    {
                        throw std::runtime_error("missing browser stream reset");
                    }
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
            co_await session.shutdown();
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
    const bool long_run = std::getenv("PACE_WEBRTC_LAB_FD") && std::getenv("PACE_WEBRTC_PERMISSION_CYCLE");
    co_await pace::with_deadline(pace::deadline::after(long_run ? 345s : 30s), exchange(ws, std::move(address)));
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
