#pragma once

#include <pace/runtime/io_context.hpp>
#include <pace/runtime/task.hpp>

#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace pace
{
/// One datagram received into a caller's buffer, from a peer of type `Peer`.
template <class Peer>
struct received_datagram
{
    /// Bytes copied into the buffer; a zero-length datagram is not end of stream.
    std::size_t size = 0;
    /// Where the datagram came from.
    Peer sender{};
    /// The datagram was larger than the buffer; its remainder was discarded.
    bool truncated = false;
};

/// What receive_from() of a datagram transport reports: `size`, `sender` (convertible to `Peer`) and `truncated`, as
/// in udp::datagram and received_datagram<Peer>.
template <class Receipt, class Peer>
concept datagram_receipt = requires(Receipt& receipt) {
    { receipt.size } -> std::convertible_to<std::size_t>;
    { receipt.sender } -> std::convertible_to<Peer>;
    { receipt.truncated } -> std::convertible_to<bool>;
};

namespace detail
{
template <class Task>
struct task_value_of
{
};

template <class T>
struct task_value_of<task<T>>
{
    using type = T;
};

template <class Transport>
using datagram_receipt_of =
    task_value_of<decltype(std::declval<Transport&>().receive_from(std::declval<std::span<std::byte>>()))>::type;
} // namespace detail

/// A path that carries whole datagrams to and from peers named by `Peer`, on one io_context: a udp::socket with
/// udp::endpoint peers, a SOCKS5 UDP association, a tunnel's datagram flow, or an application type. The contract:
/// - `send_to(bytes, peer)` sends one datagram and completes with its size once the path accepted it;
/// - `receive_from(buffer)` completes with one datagram copied into `buffer`, its sender and whether it was truncated;
/// - `close()` releases the path at once; suspended operations resume with std::errc::operation_canceled;
/// - `context()` is the io_context that runs every operation.
/// One send and one receive may be outstanding at a time unless the type documents a stricter limit. Buffers are
/// borrowed until the operation completes; the peer argument is copied before send_to() suspends.
template <class Transport, class Peer>
concept datagram_transport = requires(
    Transport& transport,
    const Transport& owner,
    std::span<std::byte> input,
    std::span<const std::byte> output,
    const Peer& peer
) {
    { transport.send_to(output, peer) } -> std::same_as<task<std::size_t>>;
    typename detail::datagram_receipt_of<Transport>;
    requires datagram_receipt<detail::datagram_receipt_of<Transport>, Peer>;
    { transport.close() } noexcept;
    { owner.context() } noexcept -> std::same_as<io_context&>;
};

template <class Peer>
class any_datagram_transport;

namespace detail
{
// The interface behind any_datagram_transport<Peer>; one model per wrapped type.
template <class Peer>
class any_datagram_base
{
public:
    any_datagram_base() = default;
    any_datagram_base(const any_datagram_base&) = delete;
    any_datagram_base& operator=(const any_datagram_base&) = delete;
    virtual ~any_datagram_base() = default;

    virtual task<std::size_t> send_to(std::span<const std::byte> bytes, Peer peer) = 0;
    virtual task<received_datagram<Peer>> receive_from(std::span<std::byte> buffer) = 0;
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
};

template <class Transport, class Peer>
class any_datagram_model final : public any_datagram_base<Peer>
{
public:
    explicit any_datagram_model(Transport&& transport)
        : wrapped(std::move(transport))
    {
    }

    // A coroutine, so that `peer` lives in this frame even if the wrapped send_to takes it by reference.
    task<std::size_t> send_to(std::span<const std::byte> bytes, Peer peer) override
    {
        co_return co_await wrapped.send_to(bytes, peer);
    }

    task<received_datagram<Peer>> receive_from(std::span<std::byte> buffer) override
    {
        using receipt = datagram_receipt_of<Transport>;
        if constexpr (std::same_as<receipt, received_datagram<Peer>>)
        {
            return wrapped.receive_from(buffer);
        }
        else
        {
            return convert(buffer);
        }
    }

    void close() noexcept override
    {
        if (std::exchange(open_, false))
        {
            wrapped.close();
        }
    }

    [[nodiscard]] bool is_open() const noexcept override
    {
        if constexpr (requires {
                          { wrapped.is_open() } noexcept -> std::same_as<bool>;
                      })
        {
            return open_ && wrapped.is_open();
        }
        else
        {
            return open_;
        }
    }

    Transport wrapped;

private:
    task<received_datagram<Peer>> convert(std::span<std::byte> buffer)
    {
        auto receipt = co_await wrapped.receive_from(buffer);
        co_return received_datagram<Peer>{
            static_cast<std::size_t>(receipt.size),
            static_cast<Peer>(std::move(receipt.sender)),
            static_cast<bool>(receipt.truncated)
        };
    }

    bool open_ = true;
};

template <class Transport>
concept valid_datagram_is_open = requires(const Transport& transport) {
    { transport.is_open() } noexcept -> std::same_as<bool>;
} || !(requires { &Transport::is_open; } || requires(Transport& transport) { transport.is_open(); });

// A concept, not a bool, so that its conjunction stops at the first false operand: the exclusion of
// any_datagram_transport itself comes first and keeps its move constructor from asking whether it is move
// constructible through the converting constructor (a constraint that depends on itself for Clang 16 to 20).
template <class Transport, class Peer>
concept erasable_datagram_transport =
    !std::same_as<std::remove_cvref_t<Transport>, any_datagram_transport<Peer>> && !std::is_reference_v<Transport>
    && !std::is_const_v<Transport> && datagram_transport<Transport, Peer> && std::move_constructible<Transport>;
} // namespace detail

/// An owning, move-only datagram_transport<Peer> that holds any type modelling it, for an API that takes "some
/// datagram path" without becoming a template. `Peer` names the far end: udp::endpoint for numeric UDP peers (a
/// udp::socket models datagram_transport<udp::socket, udp::endpoint>), or a protocol's own address type, such as a
/// SOCKS5 destination that may be a host name. It keeps the wrapped transport's contract and limits; send_to() costs
/// one virtual call and one coroutine frame, receive_from() one virtual call (plus a frame when the wrapped receipt
/// type is not received_datagram<Peer>). The wrapped transport lives on the heap. Move only while idle; a moved-from
/// object keeps its context and is closed: send_to() and receive_from() throw std::logic_error.
template <class Peer>
class any_datagram_transport
{
public:
    using peer_type = Peer;

    /// Takes ownership of `transport`, an rvalue (move a named transport in; a copyable one is never copied).
    /// Allocates once.
    template <class Transport>
    requires detail::erasable_datagram_transport<Transport, Peer>
    any_datagram_transport(
        Transport&& transport
    ) // NOLINT(google-explicit-constructor,bugprone-forwarding-reference-overload)
        : io_(&transport.context())
    {
        static_assert(
            detail::valid_datagram_is_open<Transport>,
            "pace::any_datagram_transport: an optional is_open() must be `bool is_open() const noexcept`"
        );
        if constexpr (detail::valid_datagram_is_open<Transport>)
        {
            transport_ =
                std::make_unique<detail::any_datagram_model<Transport, Peer>>(std::forward<Transport>(transport));
        }
    }

    any_datagram_transport(any_datagram_transport&& other) noexcept
        : io_(other.io_)
        , transport_(std::move(other.transport_))
    {
    }

    any_datagram_transport& operator=(any_datagram_transport&& other) noexcept
    {
        io_ = other.io_;
        transport_ = std::move(other.transport_);
        return *this;
    }

    any_datagram_transport(const any_datagram_transport&) = delete;
    any_datagram_transport& operator=(const any_datagram_transport&) = delete;
    /// Destroys the wrapped transport, which closes it as that type's destructor does.
    ~any_datagram_transport() = default;

    /// Sends one datagram to `peer`; the bytes are borrowed until completion, the peer is owned by the task.
    task<std::size_t> send_to(std::span<const std::byte> bytes, Peer peer)
    {
        require_transport();
        return transport_->send_to(bytes, std::move(peer));
    }

    /// Receives one datagram into `buffer`, borrowed until completion.
    task<received_datagram<Peer>> receive_from(std::span<std::byte> buffer)
    {
        require_transport();
        return transport_->receive_from(buffer);
    }

    /// Closes the wrapped transport at once; suspended operations end with operation_canceled. Idempotent.
    void close() noexcept
    {
        if (transport_)
        {
            transport_->close();
        }
    }

    /// False after close() or a move, or when the wrapped transport has is_open() and reports false.
    [[nodiscard]] bool is_open() const noexcept
    {
        return transport_ && transport_->is_open();
    }

    /// The context of the wrapped transport; a moved-from object still reports it.
    [[nodiscard]] io_context& context() const noexcept
    {
        return *io_;
    }

    /// The wrapped transport when it is a `Transport`, else null. Its operations count against the same limits.
    template <class Transport>
    [[nodiscard]] Transport* target() noexcept
    {
        return const_cast<Transport*>(std::as_const(*this).template target<Transport>());
    }

    template <class Transport>
    [[nodiscard]] const Transport* target() const noexcept
    {
        if constexpr (detail::erasable_datagram_transport<Transport, Peer>)
        {
            const auto* model = dynamic_cast<const detail::any_datagram_model<Transport, Peer>*>(transport_.get());
            return model ? &model->wrapped : nullptr;
        }
        else
        {
            return nullptr;
        }
    }

private:
    void require_transport() const
    {
        if (!transport_)
        {
            throw std::logic_error("any_datagram_transport was moved from");
        }
    }

    io_context* io_;
    std::unique_ptr<detail::any_datagram_base<Peer>> transport_;
};

/// Deduces the peer type from what the transport's receive_from() reports: any_datagram_transport(udp::socket) is an
/// any_datagram_transport<udp::endpoint>.
template <class Transport>
any_datagram_transport(Transport&&) -> any_datagram_transport<
    std::remove_cvref_t<decltype(std::declval<detail::datagram_receipt_of<std::remove_cvref_t<Transport>>&>().sender)>>;
} // namespace pace
