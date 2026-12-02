#include "http/datagram.hpp"

#include <pace/runtime/ascii.hpp>

#include <deque>

namespace pace::http
{
struct datagram_tunnel::state
{
    tunnel stream;
    std::shared_ptr<datagram_inbox> inbox;
    capsule_parser parser;
    std::deque<std::string> pending;
    bool sending = false, receiving = false;

    state(tunnel value, std::shared_ptr<datagram_inbox> incoming)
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

datagram_tunnel::datagram_tunnel(tunnel stream, std::shared_ptr<datagram_inbox> inbox)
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
        throw std::length_error("HTTP datagram exceeds the payload limit");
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

task<std::optional<std::string>> datagram_tunnel::receive()
{
    if (!state_ || !state_->stream.is_open())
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
        co_return co_await state_->inbox->incoming.receive();
    }
    std::array<char, 2048> buffer{};
    while (state_->pending.empty())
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
                [&](std::uint64_t, std::string bytes)
                {
                    if (state_->pending.size() < 16)
                    {
                        state_->pending.push_back(std::move(bytes));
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
    auto value = std::move(state_->pending.front());
    state_->pending.pop_front();
    co_return value;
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
bool advertises_capsules(const header_map& headers)
{
    const auto* field = headers.find("Capsule-Protocol");
    if (field == headers.end() || !std::string_view(field->value).starts_with("?1"))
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
    auto parameters = std::string_view(field->value).substr(2);
    if (!parameters.empty() && !parameters.starts_with(';'))
    {
        return false;
    }
    bool quoted = false;
    while (!parameters.empty())
    {
        const auto next = parameters.front();
        parameters.remove_prefix(1);
        if (next == '\\' && quoted && !parameters.empty())
        {
            parameters.remove_prefix(1);
        }
        else if (next == '"')
        {
            quoted = !quoted;
        }
        else if (next == ',' && !quoted)
        {
            return false;
        }
    }
    return !quoted;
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
