#pragma once
#ifdef PACE_HAS_QUIC
#include <pace/quic/connection.hpp>

namespace pace::quic
{
struct engine_access
{
    template <class P>
    static basic_connection<P> wrap(native::connection c)
    {
        return basic_connection<P>(std::move(c));
    }

    template <class P>
    using external_port = std::
        conditional_t<std::is_same_v<typename P::packet_io, io::injected>, std::optional<io::injected>, std::nullptr_t>;

    template <class P, class MakeCid, class MakeTransform>
    static native::policy_factory factory(MakeCid make_cid, external_port<P> external, MakeTransform make_transform)
    {
        using controller = typename P::congestion_control;
        static_assert(cc::controller<controller>);

        struct path_state
        {
            controller cc;
            [[no_unique_address]] typename P::path_control path;
            [[no_unique_address]] typename P::scheduler scheduler;
        };

        using packet_io = typename P::packet_io;
        constexpr bool receive_ancillary = requires(
            packet_io& io,
            io_context& loop,
            udp::endpoint to,
            udp::packet_info& info,
            std::span<std::byte> input
        ) {
            packet_io(loop, to, udp::bind_options{.packet_info = true});
            io.receive_from(input, info);
        };
        constexpr bool send_ancillary =
            requires(packet_io& io, std::span<const std::byte> output, udp::endpoint to, udp::packet_info info) {
                io.send_to(output, to, info);
            };

        struct port
        {
            bool read_info{}, mark{};
            // Cleared when the platform rejects a source address on send.
            bool choose_source = true;
            packet_io socket;

            static bool unsupported(const std::system_error& e)
            {
                return e.code() == std::errc::operation_not_supported || e.code() == std::errc::no_protocol_option
                       || e.code() == std::errc::function_not_supported;
            }

            static packet_io bind(
                io_context& io,
                const udp::endpoint& local,
                bool& enabled,
                external_port<P>& external,
                unsigned interface_index
            )
            {
                if constexpr (std::is_same_v<packet_io, quic::io::injected>)
                {
                    if (!external || interface_index)
                    {
                        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
                    }
                    if (!external->send || !external->local.port)
                    {
                        throw std::invalid_argument("expected a bound UDP port and a send callback");
                    }
                    return std::move(*std::exchange(external, std::nullopt));
                }
                else
                {
                    if constexpr (receive_ancillary)
                    {
                        try
                        {
                            enabled = true;
                            return packet_io(
                                io,
                                local,
                                udp::bind_options{
                                    .packet_info = true,
                                    .socket = {
                                        .interface_index =
                                            interface_index ? std::optional<unsigned>(interface_index) : std::nullopt
                                    }
                                }
                            );
                        }
                        catch (const std::system_error& e)
                        {
                            if (!unsupported(e))
                            {
                                throw;
                            }
                            enabled = false;
                        }
                    }
                    if (interface_index)
                    {
                        if constexpr (std::is_constructible_v<packet_io, io_context&, udp::endpoint, udp::bind_options>)
                        {
                            return packet_io(
                                io,
                                local,
                                udp::bind_options{.socket = {.interface_index = interface_index}}
                            );
                        }
                        throw std::system_error(std::make_error_code(std::errc::operation_not_supported));
                    }
                    return packet_io(io, local);
                }
            }

            static task<std::size_t> rejected()
            {
                co_return udp::send_access::check::rejected;
            }

            task<std::size_t> submit(
                std::span<const std::byte> data,
                udp::endpoint to,
                const udp::packet_info* info,
                udp::send_access::check check
            )
            {
                if constexpr (std::is_same_v<packet_io, udp::socket>)
                {
                    return udp::send_access::send(socket, data, std::move(to), info, check);
                }
                else
                {
                    if constexpr (std::is_same_v<packet_io, quic::io::injected>)
                    {
                        if (auto* shared = socket.shared_socket())
                        {
                            return udp::send_access::send(*shared, data, std::move(to), info, check);
                        }
                    }
                    if (!check.allowed())
                    {
                        return rejected();
                    }
                    if constexpr (send_ancillary)
                    {
                        if (info)
                        {
                            return socket.send_to(data, std::move(to), *info);
                        }
                    }
                    return socket.send_to(data, std::move(to));
                }
            }

            task<std::size_t> send_with_info(
                std::span<const std::byte> data,
                udp::endpoint to,
                bool marked,
                bool sourced,
                const udp::packet_info* source,
                udp::send_access::check check
            )
            {
                if constexpr (send_ancillary)
                {
                    udp::packet_info info;
                    if (marked)
                    {
                        info.ecn = 2;
                    }
                    if (sourced)
                    {
                        info.local_address = source->local_address;
                    }
                    try
                    {
                        co_return co_await submit(data, to, &info, check);
                    }
                    catch (const std::system_error& e)
                    {
                        if (!unsupported(e) && e.code() != std::errc::invalid_argument)
                        {
                            throw;
                        }
                        mark = mark && !marked;
                        choose_source = choose_source && !sourced;
                    }
                }
                co_return co_await submit(data, std::move(to), nullptr, check);
            }

            task<std::size_t> send(
                std::span<const std::byte> data,
                udp::endpoint to,
                bool ect0,
                const udp::packet_info* source,
                udp::send_access::check check
            )
            {
                if constexpr (send_ancillary)
                {
                    const bool marked = ect0 && mark;
                    const bool sourced = source && !source->local_address.empty() && choose_source;
                    if (marked || sourced)
                    {
                        return send_with_info(data, std::move(to), marked, sourced, source, check);
                    }
                }
                return submit(data, std::move(to), nullptr, check);
            }

            [[no_unique_address]] typename P::packet_transform transform;
            [[no_unique_address]] typename P::connection_id cid;
            [[no_unique_address]] std::
                conditional_t<std::is_same_v<typename P::trace, trace::qlog>, trace::none, typename P::trace> trace;

            bool can_probe_mtu{};

            port(
                io_context& io,
                udp::endpoint local,
                const MakeCid& make,
                external_port<P>& external,
                const MakeTransform& make_transform,
                unsigned interface_index
            )
                : socket(bind(io, local, read_info, external, interface_index))
                , transform(make_transform())
                , cid(make())
            {
                mark = send_ancillary;
                if constexpr (std::is_same_v<packet_io, quic::io::injected>)
                {
                    mark = socket.supports_ecn;
                    can_probe_mtu =
                        socket.dont_fragment && std::is_same_v<typename P::packet_transform, transform::identity>;
                }
                if constexpr (std::is_same_v<typename P::packet_transform, transform::identity> && requires {
                                  socket.set_dont_fragment(true);
                              })
                {
                    try
                    {
                        socket.set_dont_fragment(true);
                        can_probe_mtu = true;
                    }
                    catch (const std::system_error& e)
                    {
                        if (e.code() != std::errc::operation_not_supported && e.code() != std::errc::no_protocol_option)
                        {
                            throw;
                        }
                    }
                }
            }
        };

        constexpr bool tracing = std::is_same_v<typename P::trace, trace::qlog>;
        return {
            tracing,
            []() -> native::path_binding
            {
                auto path = std::make_shared<path_state>();
                return {
                    path,
                    &path->cc,
                    [](void* p, const cc::sample& e) { static_cast<controller*>(p)->on_packet_sent(e); },
                    [](void* p, const cc::sample& e) { static_cast<controller*>(p)->on_ack(e); },
                    [](void* p, const cc::sample& e) { static_cast<controller*>(p)->on_loss(e); },
                    [](void* p, const cc::sample& e)
                    {
                        auto& c = *static_cast<controller*>(p);
                        if constexpr (requires { c.on_ecn_ce(e); })
                        {
                            c.on_ecn_ce(e);
                        }
                        else
                        {
                            c.on_loss(e);
                        }
                    },
                    [](void* p, const cc::sample& e) { static_cast<controller*>(p)->on_persistent_congestion(e); },
                    [](void* p) -> std::uint64_t { return static_cast<controller*>(p)->congestion_window(); },
                    [](void* p) -> std::uint64_t { return static_cast<controller*>(p)->pacing_rate(); },
                    [](void* p, cc::clock::time_point sent) -> std::string_view
                    {
                        if constexpr (tracing && requires(controller& c) { c.state_name(sent); })
                        {
                            return static_cast<controller*>(p)->state_name(sent);
                        }
                        return {};
                    },
                    [](void* p) -> bool
                    {
                        auto& cc = *static_cast<controller*>(p);
                        if constexpr (requires { cc.reset_path(); })
                        {
                            cc.reset_path();
                        }
                        else if constexpr (std::is_move_assignable_v<controller>)
                        {
                            cc = controller{};
                        }
                        else if constexpr (std::is_nothrow_default_constructible_v<controller>)
                        {
                            std::destroy_at(&cc);
                            std::construct_at(&cc);
                        }
                        else
                        {
                            return false;
                        }
                        return true;
                    },
                    [](void* p, const udp::endpoint& a, const udp::endpoint& b)
                    { return static_cast<path_state*>(p)->path.accept(a, b); },
                    [](void* p, std::uint32_t id, const udp::endpoint& local, const udp::endpoint& remote)
                    {
                        auto& policy = static_cast<path_state*>(p)->path;
                        if constexpr (requires { policy.initially_backup(id, local, remote); })
                        {
                            return static_cast<bool>(policy.initially_backup(id, local, remote));
                        }
                        return false;
                    },
                    [](void* p, std::uint32_t id, unsigned consecutive)
                    {
                        auto& policy = static_cast<path_state*>(p)->path;
                        if constexpr (requires { policy.abandon_after_pto(id, consecutive); })
                        {
                            return static_cast<bool>(policy.abandon_after_pto(id, consecutive));
                        }
                        return path::standard{}.abandon_after_pto(id, consecutive);
                    },
                    [](void* p, std::span<const sched::path_candidate> candidates) -> std::uint32_t
                    {
                        auto& scheduler = static_cast<path_state*>(p)->scheduler;
                        if constexpr (requires { scheduler(candidates); })
                        {
                            return scheduler(candidates);
                        }
                        else
                        {
                            return sched::min_rtt{}(candidates);
                        }
                    },
                    std::is_same_v<typename P::scheduler, sched::primary_backup> ? "primary_backup"
                    : std::is_same_v<typename P::scheduler, sched::min_rtt>      ? "min_rtt"
                                                                                 : "custom",
                    [](void* p, const udp::endpoint& a) -> udp::endpoint
                    {
                        auto& scheduler = static_cast<path_state*>(p)->scheduler;
                        if constexpr (requires { scheduler(a); })
                        {
                            return scheduler(a);
                        }
                        else
                        {
                            return a;
                        }
                    }
                };
            },
            [make_cid = std::move(make_cid),
             make_transform = std::move(make_transform),
             external = std::move(external)](io_context& io, udp::endpoint local, unsigned interface_index) mutable
                -> native::socket_binding
            {
                auto socket =
                    std::make_shared<port>(io, std::move(local), make_cid, external, make_transform, interface_index);
                decltype(native::socket_binding::receive) receive = nullptr;
                if constexpr (!std::is_same_v<packet_io, quic::io::injected>)
                {
                    receive = [](void* p, std::span<std::byte> data, udp::packet_info& info) -> task<udp::datagram>
                    {
                        auto& binding = *static_cast<port*>(p);
                        if constexpr (receive_ancillary)
                        {
                            if (binding.read_info)
                            {
                                try
                                {
                                    co_return co_await binding.socket.receive_from(data, info);
                                }
                                catch (const std::system_error& e)
                                {
                                    if (!port::unsupported(e))
                                    {
                                        throw;
                                    }
                                    binding.read_info = false;
                                }
                            }
                        }
                        co_return co_await binding.socket.receive_from(data);
                    };
                }
                native::socket_binding binding{
                    socket,
                    [](void* p) { return static_cast<port*>(p)->socket.local_endpoint(); },
                    [](void* p) { static_cast<port*>(p)->socket.close(); },
                    receive,
                    [](void* p,
                       std::span<const std::byte> data,
                       udp::endpoint to,
                       bool ect0,
                       const udp::packet_info* source,
                       udp::send_access::check check)
                    { return static_cast<port*>(p)->send(data, std::move(to), ect0, source, check); },
                    [](void* p, std::vector<std::byte>& data)
                    {
                        auto& s = *static_cast<port*>(p);
                        if constexpr (!tracing)
                        {
                            s.trace.packet(true, data.size());
                        }
                        return s.transform.encode(data);
                    },
                    [](void* p, std::vector<std::byte>& data)
                    {
                        auto& s = *static_cast<port*>(p);
                        if constexpr (!tracing)
                        {
                            s.trace.packet(false, data.size());
                        }
                        return s.transform.decode(data);
                    },
                    [](void* p) { return static_cast<port*>(p)->cid(); },
                    socket->can_probe_mtu,
                    [](void* p) { return static_cast<port*>(p)->mark; }
                };
#if defined(__linux__)
                if constexpr (std::is_same_v<packet_io, udp::socket>)
                {
                    binding.native_udp = &socket->socket;
                }
#endif
                return binding;
            }
        };
    }

    template <class P, class MakeCid>
    static native::policy_factory factory(MakeCid make_cid, external_port<P> external = {})
    {
        return factory<P>(std::move(make_cid), std::move(external), [] { return typename P::packet_transform{}; });
    }

    template <class P>
    static native::policy_factory factory()
    {
        return factory<P>([] { return typename P::connection_id{}; });
    }
};

template <class Policies>
basic_connection<Policies>::basic_connection(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    const transport_options& options
)
requires injected_io<Policies>
    : native::connection(
          loop,
          cfg,
          options,
          engine_access::factory<Policies>([] { return typename Policies::connection_id{}; }, std::move(port))
      )
{
}

template <class Policies>
basic_connection<Policies>::basic_connection(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    Policies::packet_transform transform,
    const transport_options& options
)
requires injected_io<Policies>
    : native::connection(
          loop,
          cfg,
          options,
          engine_access::factory<Policies>(
              [] { return typename Policies::connection_id{}; },
              std::move(port),
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_connection<P>::basic_connection(io_context& io, const tls::config& cfg, const transport_options& options)
    : native::connection(io, cfg, options, engine_access::factory<P>())
{
}

template <class P>
basic_connection<P>::basic_connection(
    io_context& io,
    const tls::config& cfg,
    P::packet_transform transform,
    const transport_options& options
)
    : native::connection(
          io,
          cfg,
          options,
          engine_access::factory<P>(
              [] { return typename P::connection_id{}; },
              {},
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_connection<P>::basic_connection(native::connection c)
    : native::connection(std::move(c))
{
}

template <class P>
typename P::congestion_control& basic_connection<P>::congestion()
{
    return *static_cast<typename P::congestion_control*>(congestion_state());
}

template <class Policies>
basic_endpoint<Policies>::basic_endpoint(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    const transport_options& options
)
requires injected_io<Policies>
    : native::listener(
          loop,
          udp::endpoint{},
          cfg,
          options,
          engine_access::factory<Policies>([] { return typename Policies::connection_id{}; }, std::move(port))
      )
{
}

template <class Policies>
basic_endpoint<Policies>::basic_endpoint(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    Policies::packet_transform transform,
    const transport_options& options
)
requires injected_io<Policies>
    : native::listener(
          loop,
          udp::endpoint{},
          cfg,
          options,
          engine_access::factory<Policies>(
              [] { return typename Policies::connection_id{}; },
              std::move(port),
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_endpoint<P>::basic_endpoint(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    const transport_options& options
)
    : native::listener(io, std::move(local), cfg, options, engine_access::factory<P>())
{
}

template <class P>
basic_endpoint<P>::basic_endpoint(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    P::connection_id issuer,
    const transport_options& options
)
    : native::listener(
          io,
          std::move(local),
          cfg,
          options,
          engine_access::factory<P>([issuer = std::move(issuer)] { return issuer; })
      )
{
}

template <class P>
basic_endpoint<P>::basic_endpoint(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    P::connection_id issuer,
    P::packet_transform transform,
    const transport_options& options
)
    : native::listener(
          io,
          std::move(local),
          cfg,
          options,
          engine_access::factory<P>(
              [issuer = std::move(issuer)] { return issuer; },
              {},
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
task<basic_connection<P>> accept_native(task<native::connection> pending)
{
    co_return engine_access::wrap<P>(co_await std::move(pending));
}

template <class P>
task<basic_connection<P>> basic_endpoint<P>::accept(std::chrono::milliseconds timeout)
{
    return accept_native<P>(native::listener::accept_connection(timeout));
}
} // namespace pace::quic
#endif
