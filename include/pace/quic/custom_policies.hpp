#pragma once
// The member definitions of basic_connection and basic_listener. Include this header to use a policy set other than
// default_policies; <pace/quic.hpp> provides the default ones.
#ifdef PACE_HAS_QUIC
#include <pace/quic/connection.hpp>
#include <pace/quic/listener_group.hpp>
#include <pace/quic/load_balancer.hpp>

#include <stdexcept>

namespace pace::quic::detail
{
// Opens the UDP socket of one worker of a listener group: bound with SO_REUSEPORT (SO_REUSEPORT_LB on FreeBSD), or
// not bound at all.
udp::socket open_group_socket(io_context&, const udp::endpoint& local, const udp::bind_options&, group_socket);

struct engine_access
{
    template <class P>
    static basic_connection<P> wrap(connection_base c)
    {
        return basic_connection<P>(std::move(c));
    }

    template <class P>
    using external_port = std::conditional_t<injected_io<P>, std::optional<io::injected>, std::nullptr_t>;

    // `group` opens the first socket of a listener group's worker; later sockets are ordinary.
    template <class P, class MakeCid, class MakeTransform>
    static policy_factory factory(
        MakeCid make_cid,
        external_port<P> external,
        MakeTransform make_transform,
        group_socket group = group_socket::none
    )
    {
        static_assert(check_policies<P>());
        if constexpr (!policy_set<P>)
        {
            // check_policies has reported the policy set; nothing below is instantiated for it.
            throw std::logic_error("invalid QUIC policy set");
        }
        else
        {
            return make_factory<P>(std::move(make_cid), std::move(external), std::move(make_transform), group);
        }
    }

    template <class P, class MakeCid, class MakeTransform>
    static policy_factory make_factory(
        MakeCid make_cid,
        external_port<P> external,
        MakeTransform make_transform,
        group_socket group
    )
    {
        using controller = P::congestion_control;
        // MSVC 19.38 requires typename before P:: in a member declaration, which clang-tidy reports as redundant;
        // an alias declaration needs it on no compiler.
        using path_control = P::path_control;
        using scheduler_type = P::scheduler;
        using transform_type = P::packet_transform;
        using cid_type = P::connection_id;
        using tracer_type = P::tracer;

        struct path_state
        {
            controller cc;
            [[no_unique_address]] path_control path;
            [[no_unique_address]] scheduler_type scheduler;
        };

        using packet_io = P::packet_io;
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
                unsigned interface_index,
                [[maybe_unused]] group_socket group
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
                    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): checked above
                    return std::move(*std::exchange(external, std::nullopt));
                }
                else
                {
                    if constexpr (receive_ancillary)
                    {
                        try
                        {
                            enabled = true;
                            const udp::bind_options options{
                                .packet_info = true,
                                .socket = {
                                    .interface_index =
                                        interface_index ? std::optional<unsigned>(interface_index) : std::nullopt
                                }
                            };
                            if constexpr (std::is_same_v<packet_io, udp::socket>)
                            {
                                if (group != group_socket::none)
                                {
                                    return open_group_socket(io, local, options, group);
                                }
                            }
                            return packet_io(io, local, options);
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
                    if constexpr (std::is_same_v<packet_io, udp::socket>)
                    {
                        if (group != group_socket::none)
                        {
                            return open_group_socket(io, local, udp::bind_options{}, group);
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

            [[no_unique_address]] transform_type transform;
            [[no_unique_address]] cid_type cid;
            [[no_unique_address]] tracer_type tracer;

            bool can_probe_mtu{};

            port(
                io_context& io,
                const udp::endpoint& local,
                const MakeCid& make,
                external_port<P>& external,
                const MakeTransform& make_transform,
                unsigned interface_index,
                group_socket group
            )
                : socket(bind(io, local, read_info, external, interface_index, group))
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

        return {
            []() -> path_binding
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
                        if constexpr (requires(controller& c) { c.state_name(sent); })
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
                        return static_cast<bool>(policy.initially_backup(id, local, remote));
                    },
                    [](void* p, std::uint32_t id, unsigned consecutive)
                    {
                        auto& policy = static_cast<path_state*>(p)->path;
                        return static_cast<bool>(policy.abandon_after_pto(id, consecutive));
                    },
                    [](void* p, std::span<const sched::path_candidate> candidates) -> std::uint32_t
                    { return static_cast<std::uint32_t>(static_cast<path_state*>(p)->scheduler(candidates)); },
                    std::is_same_v<typename P::scheduler, sched::primary_backup> ? "primary_backup"
                    : std::is_same_v<typename P::scheduler, sched::min_rtt>      ? "min_rtt"
                                                                                 : "custom"
                };
            },
            [make_cid = std::move(make_cid),
             make_transform = std::move(make_transform),
             external = std::move(external),
             group](io_context& io, const udp::endpoint& local, unsigned interface_index) mutable -> socket_binding
            {
                auto socket = std::make_shared<port>(
                    io,
                    local,
                    make_cid,
                    external,
                    make_transform,
                    interface_index,
                    std::exchange(group, group_socket::none)
                );
                decltype(socket_binding::receive) receive = nullptr;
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
                socket_binding binding{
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
                        s.tracer.packet(true, data.size());
                        return static_cast<bool>(s.transform.encode(data));
                    },
                    [](void* p, std::vector<std::byte>& data)
                    {
                        auto& s = *static_cast<port*>(p);
                        s.tracer.packet(false, data.size());
                        return static_cast<bool>(s.transform.decode(data));
                    },
                    [](void* p) { return static_cast<port*>(p)->cid(); },
                    socket->can_probe_mtu,
                    [](void* p) { return static_cast<port*>(p)->mark; }
                };
                if constexpr (
                    std::is_same_v<transform_type, transform::identity> && std::is_same_v<tracer_type, trace::none>
                )
                {
                    binding.encode = nullptr;
                    binding.decode = nullptr;
                }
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
    static policy_factory factory(MakeCid make_cid, external_port<P> external = {})
    {
        return factory<P>(std::move(make_cid), std::move(external), [] { return typename transform_of<P>::type{}; });
    }

    template <class P>
    static policy_factory factory()
    {
        return factory<P>([] { return typename connection_id_of<P>::type{}; });
    }
};

template <class P>
task<basic_connection<P>> accept_native(task<connection_base> pending)
{
    co_return engine_access::wrap<P>(co_await std::move(pending));
}
} // namespace pace::quic::detail

namespace pace::quic
{
template <class Policies>
basic_connection<Policies>::basic_connection(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    const transport_options& options
)
requires injected_io<Policies>
    : connection_base(
          loop,
          cfg,
          options,
          detail::engine_access::factory<Policies>(
              [] { return typename detail::connection_id_of<Policies>::type{}; },
              std::move(port)
          )
      )
{
}

template <class Policies>
basic_connection<Policies>::basic_connection(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    detail::transform_of<Policies>::type transform,
    const transport_options& options
)
requires injected_io<Policies>
    : connection_base(
          loop,
          cfg,
          options,
          detail::engine_access::factory<Policies>(
              [] { return typename detail::connection_id_of<Policies>::type{}; },
              std::move(port),
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_connection<P>::basic_connection(io_context& io, const tls::config& cfg, const transport_options& options)
    : connection_base(io, cfg, options, detail::engine_access::factory<P>())
{
}

template <class P>
basic_connection<P>::basic_connection(
    io_context& io,
    const tls::config& cfg,
    detail::transform_of<P>::type transform,
    const transport_options& options
)
    : connection_base(
          io,
          cfg,
          options,
          detail::engine_access::factory<P>(
              [] { return typename detail::connection_id_of<P>::type{}; },
              {},
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_connection<P>::basic_connection(connection_base c)
    : connection_base(std::move(c))
{
}

template <class P>
detail::controller_of<P>::type& basic_connection<P>::congestion(std::uint32_t path_id)
{
    return *static_cast<detail::controller_of<P>::type*>(congestion_state(path_id));
}

template <class Policies>
basic_listener<Policies>::basic_listener(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    const transport_options& options
)
requires injected_io<Policies>
    : listener_base(
          loop,
          udp::endpoint{},
          cfg,
          options,
          detail::engine_access::factory<Policies>(
              [] { return typename detail::connection_id_of<Policies>::type{}; },
              std::move(port)
          )
      )
{
}

template <class Policies>
basic_listener<Policies>::basic_listener(
    io_context& loop,
    const tls::config& cfg,
    io::injected port,
    detail::transform_of<Policies>::type transform,
    const transport_options& options
)
requires injected_io<Policies>
    : listener_base(
          loop,
          udp::endpoint{},
          cfg,
          options,
          detail::engine_access::factory<Policies>(
              [] { return typename detail::connection_id_of<Policies>::type{}; },
              std::move(port),
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_listener<P>::basic_listener(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    const transport_options& options
)
    : listener_base(io, std::move(local), cfg, options, detail::engine_access::factory<P>())
{
}

template <class P>
basic_listener<P>::basic_listener(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    detail::connection_id_of<P>::type issuer,
    const transport_options& options
)
    : listener_base(
          io,
          std::move(local),
          cfg,
          options,
          detail::engine_access::factory<P>([issuer = std::move(issuer)] { return issuer; })
      )
{
}

template <class P>
basic_listener<P>::basic_listener(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    detail::connection_id_of<P>::type issuer,
    detail::transform_of<P>::type transform,
    const transport_options& options
)
    : listener_base(
          io,
          std::move(local),
          cfg,
          options,
          detail::engine_access::factory<P>(
              [issuer = std::move(issuer)] { return issuer; },
              {},
              [transform = std::move(transform)] { return transform; }
          )
      )
{
}

template <class P>
basic_listener<P>::basic_listener(
    io_context& io,
    udp::endpoint local,
    const tls::config& cfg,
    const transport_options& options,
    detail::policy_factory factory,
    detail::group_member member
)
    : listener_base(io, std::move(local), cfg, options, std::move(factory), std::move(member))
{
}

template <class P>
task<basic_connection<P>> basic_listener<P>::accept()
{
    return detail::accept_native<P>(listener_base::accept_connection());
}

template <class P>
basic_listener_group<P>::basic_listener_group(
    runtime& workers,
    udp::endpoint local,
    const tls::config& config,
    const transport_options& options,
    const listener_group_options& group
)
    : listener_group_base(
          workers.size(),
          group,
          std::is_same_v<typename detail::connection_id_of<P>::type, cid::quic_lb>
      )
{
    open(workers, std::move(local), config, [] { return typename detail::connection_id_of<P>::type{}; }, options);
}

template <class P>
basic_listener_group<P>::basic_listener_group(
    runtime& workers,
    udp::endpoint local,
    const tls::config& config,
    detail::connection_id_of<P>::type issuer,
    const transport_options& options,
    const listener_group_options& group
)
    : listener_group_base(
          workers.size(),
          group,
          std::is_same_v<typename detail::connection_id_of<P>::type, cid::quic_lb>
      )
{
    open(workers, std::move(local), config, [issuer = std::move(issuer)] { return issuer; }, options);
}

template <class P>
template <class MakeCid>
void basic_listener_group<P>::open(
    runtime& workers,
    udp::endpoint local,
    const tls::config& config,
    MakeCid make_cid,
    const transport_options& options
)
{
    static_assert(
        std::is_same_v<typename P::packet_io, io::udp_socket>,
        "a QUIC listener group binds its own PACE UDP sockets: packet_io must be io::udp_socket"
    );
    listeners_.reserve(size());
    local = reserve(workers.context(0), std::move(local));
    for (std::size_t index = 0; index < size(); ++index)
    {
        if (index == 1)
        {
            // The first worker resolves port 0; the others bind the port it chose.
            local = listeners_.front()->local_endpoint();
        }
        listeners_.push_back(
            std::unique_ptr<basic_listener<P>>(new basic_listener<P>(
                workers.context(index),
                local,
                config,
                options,
                detail::engine_access::factory<P>(
                    make_cid,
                    {},
                    [] { return typename detail::transform_of<P>::type{}; },
                    socket_mode(index)
                ),
                member(index)
            ))
        );
    }
    start();
}

template <class P>
basic_listener<P>& basic_listener_group<P>::operator[](std::size_t worker)
{
    return *listeners_.at(worker);
}
} // namespace pace::quic
#endif
