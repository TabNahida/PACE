#include "http/datagram.hpp"

#include <pace/runtime/ascii.hpp>
#include "http/multiplex_fields.hpp"

#include <deque>

namespace pace::http
{
struct datagram_tunnel::state
{
    tunnel stream;
    std::shared_ptr<detail::datagram_inbox> inbox;
    capsule_parser parser;
    std::function<void(std::uint64_t, std::string)> on_capsule;
    // An observed capsule arrived since receive_any() last looked, which returns then (`interruptible`).
    bool capsule_seen = false, interruptible = false;
    std::deque<std::vector<std::byte>> pending;
    // Received datagrams discarded because 16 were already pending (HTTP Datagrams are unreliable).
    std::uint64_t dropped = 0;
    bool sending = false, receiving = false;

    state(tunnel value, std::shared_ptr<detail::datagram_inbox> incoming)
        : stream(std::move(value))
        , inbox(std::move(incoming))
    {
    }

    ~state()
    {
        close();
    }

    void close() noexcept
    {
        if (inbox)
        {
            inbox->finish();
        }
        stream.close();
    }
};

namespace
{
// Ends a receive_any() that found an observed capsule before a datagram.
struct capsule_arrived : std::exception
{
};

class pending_operation
{
public:
    explicit pending_operation(bool& active)
        : active_(active)
    {
        active_ = true;
    }

    pending_operation(const pending_operation&) = delete;
    pending_operation& operator=(const pending_operation&) = delete;

    ~pending_operation()
    {
        active_ = false;
    }

private:
    bool& active_;
};
} // namespace

datagram_tunnel::datagram_tunnel(tunnel stream)
    : datagram_tunnel(std::move(stream), {})
{
}

datagram_tunnel::datagram_tunnel(tunnel stream, std::shared_ptr<detail::datagram_inbox> inbox)
    : state_(std::make_unique<state>(std::move(stream), std::move(inbox)))
{
}

datagram_tunnel::datagram_tunnel(datagram_tunnel&&) noexcept = default;
datagram_tunnel& datagram_tunnel::operator=(datagram_tunnel&&) noexcept = default;
datagram_tunnel::~datagram_tunnel() = default;

std::size_t datagram_tunnel::max_payload_size() const
{
    if (!state_ || !state_->stream.is_open() || (state_->inbox && state_->inbox->ended))
    {
        return 0;
    }
    if (state_->inbox && state_->inbox->quic_limit)
    {
        return state_->inbox->quic_limit().value_or(capsule_payload_limit);
    }
    return capsule_payload_limit;
}

std::uint64_t datagram_tunnel::dropped_incoming() const noexcept
{
    if (!state_)
    {
        return 0;
    }
    return state_->inbox ? state_->inbox->dropped : state_->dropped;
}

bool datagram_tunnel::uses_quic_datagrams() const
{
    return state_ && state_->inbox && state_->inbox->quic_limit && state_->inbox->quic_limit().has_value();
}

io_context& datagram_tunnel::context() const noexcept
{
    return state_->stream.context();
}

task<bool> datagram_tunnel::send(std::span<const std::byte> bytes)
{
    if (!state_ || !state_->stream.is_open() || (state_->inbox && state_->inbox->ended))
    {
        throw std::system_error(std::make_error_code(std::errc::connection_aborted));
    }
    if (bytes.size() > max_payload_size())
    {
        throw std::system_error(
            std::make_error_code(std::errc::message_size),
            "HTTP datagram exceeds the payload limit"
        );
    }
    if (uses_quic_datagrams())
    {
        co_return state_->inbox->quic_send(bytes);
    }
    if (state_->sending)
    {
        co_return false;
    }
    const pending_operation guard(state_->sending);
    std::string capsule;
    append_varint(capsule, datagram_capsule);
    append_varint(capsule, bytes.size());
    if (!bytes.empty())
    {
        capsule.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    try
    {
        co_await state_->stream.write_all(as_bytes(capsule));
    }
    catch (...)
    {
        close();
        throw;
    }
    co_return true;
}

task<std::optional<std::vector<std::byte>>> datagram_tunnel::receive()
{
    if (!state_)
    {
        co_return std::nullopt;
    }
    if (state_->receiving)
    {
        throw std::logic_error("an HTTP datagram receive is already pending");
    }
    const pending_operation guard(state_->receiving);
    if (state_->inbox)
    {
        auto& inbox = *state_->inbox;
        inbox.check_failure();
        auto packet = co_await inbox.incoming.receive();
        inbox.check_failure();
        co_return packet;
    }
    if (!state_->stream.is_open())
    {
        co_return std::nullopt;
    }
    std::array<char, 2048> buffer{};
    while (state_->pending.empty() && !(state_->interruptible && state_->capsule_seen))
    {
        const auto count = co_await state_->stream.read_some(as_writable_bytes(std::span(buffer)));
        if (!count)
        {
            try
            {
                state_->parser.finish();
            }
            catch (...)
            {
                close();
                throw;
            }
            close();
            co_return std::nullopt;
        }
        try
        {
            state_->parser.feed(
                std::string_view(buffer.data(), count),
                [&](std::uint64_t type, std::string bytes)
                {
                    if (type != datagram_capsule)
                    {
                        if (state_->on_capsule)
                        {
                            state_->on_capsule(type, std::move(bytes));
                            state_->capsule_seen = true;
                        }
                    }
                    else if (state_->pending.size() < 16)
                    {
                        const auto payload = as_bytes(bytes);
                        state_->pending.emplace_back(payload.begin(), payload.end());
                    }
                    else
                    {
                        ++state_->dropped;
                    }
                }
            );
        }
        catch (...)
        {
            close();
            throw;
        }
    }
    if (state_->pending.empty())
    {
        // receive_any(): an observed capsule arrived first.
        throw capsule_arrived{};
    }
    auto value = std::move(state_->pending.front());
    state_->pending.pop_front();
    co_return value;
}

task<datagram_access::received> datagram_access::receive_any(datagram_tunnel& tunnel)
{
    auto* state = tunnel.state_.get();
    if (!state || state->inbox)
    {
        auto datagram = co_await tunnel.receive();
        const bool ended = !datagram;
        co_return received{std::move(datagram), ended};
    }
    state->capsule_seen = false;
    state->interruptible = true;
    try
    {
        auto datagram = co_await tunnel.receive();
        state->interruptible = false;
        const bool ended = !datagram;
        co_return received{std::move(datagram), ended};
    }
    catch (const capsule_arrived&)
    {
        state->interruptible = false;
        state->capsule_seen = false;
    }
    co_return received{};
}

void datagram_tunnel::close() noexcept
{
    if (state_)
    {
        state_->close();
    }
}

task<datagram_tunnel> body_writer::accept_datagrams(response head) const
{
    if (!datagram_protocol_ && head.status != 101)
    {
        throw std::logic_error("HTTP datagrams require extended CONNECT or Upgrade");
    }
    head.content_type.clear();
    datagram_access::validate(head);
    head.headers.erase_if([](const auto& field) { return ascii::iequals(field.name, "Capsule-Protocol"); });
    head.headers.push_back({"Capsule-Protocol", "?1"});
    auto transport = co_await accept_tunnel(std::move(head));
    if (datagram_protocol_)
    {
        *datagram_protocol_ = true;
    }
    if (datagrams_)
    {
        datagrams_->active = true;
        if (auto activate = std::exchange(datagrams_->on_accept, {}))
        {
            activate();
        }
    }
    co_return datagram_access::bind(std::move(transport), datagrams_);
}

std::optional<std::vector<std::byte>> datagram_access::try_receive(datagram_tunnel& tunnel)
{
    if (!tunnel.state_ || tunnel.state_->receiving)
    {
        return std::nullopt;
    }
    if (tunnel.state_->inbox)
    {
        return tunnel.state_->inbox->incoming.try_receive();
    }
    if (tunnel.state_->pending.empty())
    {
        return std::nullopt;
    }
    auto value = std::move(tunnel.state_->pending.front());
    tunnel.state_->pending.pop_front();
    return value;
}

detail::datagram_inbox* datagram_access::inbox(const datagram_tunnel& tunnel) noexcept
{
    return tunnel.state_ ? tunnel.state_->inbox.get() : nullptr;
}

void datagram_access::observe(
    datagram_tunnel& tunnel,
    capsule_parser::type_filter accepts,
    std::function<void(std::uint64_t, std::string)> observer
)
{
    if (auto* incoming = inbox(tunnel))
    {
        observe(*incoming, accepts, std::move(observer));
        return;
    }
    tunnel.state_->parser.accept(accepts);
    tunnel.state_->on_capsule = std::move(observer);
}

void datagram_access::observe(
    detail::datagram_inbox& inbox,
    capsule_parser::type_filter accepts,
    std::function<void(std::uint64_t, std::string)> observer
)
{
    inbox.parser.accept(accepts);
    inbox.on_capsule = std::move(observer);
    for (auto& [type, value] : std::exchange(inbox.held_capsules, {}))
    {
        if (accepts(type) && inbox.on_capsule)
        {
            inbox.on_capsule(type, std::move(value));
        }
    }
    if (inbox.ended)
    {
        // The connection read the end of the stream (or reset it) before the tunnel's user bound it: finish() found
        // no observer then.
        inbox.on_capsule = {};
        inbox.notify_finish();
    }
}

void datagram_access::hold_capsules(detail::datagram_inbox& inbox, capsule_parser::type_filter accepts)
{
    inbox.parser.accept(accepts);
    inbox.on_capsule = [&inbox](std::uint64_t type, std::string value)
    {
        if (inbox.held_capsules.size() == 8)
        {
            throw capsule_error("too many HTTP capsules before the session started");
        }
        inbox.held_capsules.emplace_back(type, std::move(value));
    };
}

task<void> datagram_access::send_capsule(datagram_tunnel& tunnel, std::uint64_t type, std::string_view value)
{
    auto& state = *tunnel.state_;
    while (state.sending)
    {
        co_await state.stream.context().yield();
    }
    if (!state.stream.is_open())
    {
        throw std::system_error(std::make_error_code(std::errc::connection_aborted));
    }
    const pending_operation guard(state.sending);
    std::string capsule;
    append_varint(capsule, type);
    append_varint(capsule, value.size());
    capsule.append(value);
    co_await state.stream.write_all(as_bytes(capsule));
}

task<void> datagram_access::shutdown_write(datagram_tunnel& tunnel)
{
    auto& state = *tunnel.state_;
    while (state.sending)
    {
        co_await state.stream.context().yield();
    }
    co_await state.stream.shutdown_write();
}

std::size_t datagram_access::max_receive_payload_size(const datagram_tunnel& tunnel)
{
    if (!tunnel.state_ || !tunnel.state_->stream.is_open() || (tunnel.state_->inbox && tunnel.state_->inbox->ended))
    {
        return 0;
    }
    if (tunnel.uses_quic_datagrams())
    {
        return tunnel.state_->inbox->quic_receive_limit();
    }
    return capsule_payload_limit;
}

task<bool> datagram_access::wait_payload_size(const datagram_tunnel& tunnel, std::size_t minimum)
{
    while (tunnel.max_payload_size() < minimum)
    {
        if (!tunnel.uses_quic_datagrams() || tunnel.state_->inbox->quic_send_ceiling() < minimum)
        {
            co_return false;
        }
        co_await tunnel.state_->inbox->quic_wait();
    }
    co_return true;
}

void datagram_access::prepare(request& outgoing)
{
    if (outgoing.method != "CONNECT" || outgoing.connect_protocol.empty() || !outgoing.body.empty()
        || !outgoing.trailers.empty())
    {
        throw std::invalid_argument("HTTP datagram tunnels require an extended CONNECT without content");
    }
    outgoing.headers.erase_if([](const auto& field) { return ascii::iequals(field.name, "Capsule-Protocol"); });
    outgoing.headers.push_back({"Capsule-Protocol", "?1"});
}

namespace
{
bool consume_sf_string(std::string_view& value)
{
    value.remove_prefix(1);
    while (!value.empty())
    {
        const auto byte = static_cast<unsigned char>(value.front());
        value.remove_prefix(1);
        if (byte == '\\')
        {
            if (!value.starts_with('"') && !value.starts_with('\\'))
            {
                return false;
            }
            value.remove_prefix(1);
        }
        else if (byte == '"')
        {
            return true;
        }
        else if (byte < 0x20 || byte > 0x7e)
        {
            return false;
        }
    }
    return false;
}

bool sf_binary(std::string_view value)
{
    if (value.size() < 2 || value.back() != ':')
    {
        return false;
    }
    value.remove_prefix(1);
    value.remove_suffix(1);
    const auto encoded = value.substr(0, value.find('='));
    const auto padding = value.size() - encoded.size();
    return encoded.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/")
               == std::string_view::npos
           && encoded.size() % 4 != 1
           && (!padding
               || (value.size() % 4 == 0
                   && (value.substr(encoded.size()) == "=" || value.substr(encoded.size()) == "==")));
}

bool sf_number(std::string_view value)
{
    if (value.starts_with('-'))
    {
        value.remove_prefix(1);
    }
    const auto dot = value.find('.');
    const auto whole = value.substr(0, dot);
    if (whole.empty() || whole.size() > (dot == std::string_view::npos ? 15 : 12)
        || !std::ranges::all_of(whole, multiplex_fields::digit))
    {
        return false;
    }
    if (dot == std::string_view::npos)
    {
        return true;
    }
    const auto fraction = value.substr(dot + 1);
    return !fraction.empty() && fraction.size() <= 3 && std::ranges::all_of(fraction, multiplex_fields::digit);
}

bool consume_sf_value(std::string_view& input)
{
    if (input.starts_with('"'))
    {
        return consume_sf_string(input);
    }
    auto value = input.substr(0, input.find(';'));
    input.remove_prefix(value.size());
    if (value.empty())
    {
        return false;
    }
    switch (value.front())
    {
        case ':':
            return sf_binary(value);
        case '?':
            return value == "?0" || value == "?1";
        default:
            if (value.starts_with('-') || multiplex_fields::digit(value.front()))
            {
                return sf_number(value);
            }
            if (!multiplex_fields::alpha(value.front()) && !value.starts_with('*'))
            {
                return false;
            }
            while (!value.empty())
            {
                const auto part = value.substr(0, value.find_first_of(":/"));
                if (!part.empty() && !multiplex_fields::valid_token(part))
                {
                    return false;
                }
                value.remove_prefix(std::min(value.size(), part.size() + 1));
            }
            return true;
    }
}

bool advertises_capsules(const header_map& headers)
{
    const auto* field = headers.find("Capsule-Protocol");
    if (field == headers.end())
    {
        return false;
    }
    if (std::any_of(
            field + 1,
            headers.end(),
            [](const auto& other) { return ascii::iequals(other.name, "Capsule-Protocol"); }
        ))
    {
        return false;
    }
    const auto value = std::string_view(field->value);
    const auto first = value.find_first_not_of(' ');
    if (first == std::string_view::npos)
    {
        return false;
    }
    auto parameters = value.substr(first, value.find_last_not_of(' ') - first + 1);
    if (!parameters.starts_with("?1"))
    {
        return false;
    }
    parameters.remove_prefix(2);
    constexpr std::string_view key_start = "abcdefghijklmnopqrstuvwxyz*";
    constexpr std::string_view key_characters = "abcdefghijklmnopqrstuvwxyz*0123456789_-.";
    while (parameters.starts_with(';'))
    {
        parameters.remove_prefix(1);
        parameters.remove_prefix(std::min(parameters.size(), parameters.find_first_not_of(' ')));
        if (parameters.empty() || key_start.find(parameters.front()) == std::string_view::npos)
        {
            return false;
        }
        parameters.remove_prefix(std::min(parameters.size(), parameters.find_first_not_of(key_characters)));
        if (parameters.starts_with('='))
        {
            parameters.remove_prefix(1);
            if (!consume_sf_value(parameters))
            {
                return false;
            }
        }
    }
    return parameters.empty();
}
} // namespace

void datagram_access::validate(const response& incoming, bool require_header)
{
    if (require_header && !advertises_capsules(incoming.headers))
    {
        throw protocol_error("peer did not advertise Capsule-Protocol");
    }
    if (incoming.status == 204 || incoming.status == 205 || incoming.status == 206
        || incoming.headers.find("Content-Type") != incoming.headers.end() || incoming.representation_length
        || incoming.headers.find("Content-Length") != incoming.headers.end()
        || incoming.headers.find("Transfer-Encoding") != incoming.headers.end())
    {
        throw protocol_error("invalid HTTP datagram tunnel response");
    }
}
} // namespace pace::http
