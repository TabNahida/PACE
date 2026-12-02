#include <pace/dns/encrypted.hpp>
#include <pace/runtime/operation.hpp>
#include <pace/runtime/task_group.hpp>
#include "dns/transport.hpp"
#include "dns_encrypted/bootstrap.hpp"
#include "dns_encrypted/framing.hpp"
#include "dns_encrypted/profiles.hpp"
#include "http/pool.hpp"
#include "http/url.hpp"
#ifdef PACE_DOH_HTTP2
#include "http2/pool.hpp"
#endif
#ifdef PACE_HAS_HTTP3
#include "http3/pool.hpp"
#include "quic/driver.hpp"
#endif
#include "tls/authentication.hpp"
#include "tls/protocol_driver.hpp"

#include <limits>
#include <map>
#ifndef _WIN32
#include <netdb.h>
#endif

namespace pace::dns
{
namespace
{
constexpr std::string_view media_type = "application/dns-message";

struct doh_endpoint
{
    http::http_url::destination uri;
    std::string before;
    std::string after;
};

doh_endpoint parse_template(std::string input, doh_method method)
{
    const auto brace = input.find('{');
    std::string_view expression;
    if (brace != std::string::npos)
    {
        const auto end = input.find('}', brace);
        if (end == std::string::npos || input.find_first_of("{}", end + 1) != std::string::npos)
        {
            throw std::invalid_argument("invalid DoH URI template");
        }
        expression = std::string_view(input).substr(brace, end - brace + 1);
        if (expression != "{?dns}" && expression != "{&dns}" && expression != "{dns}")
        {
            throw std::invalid_argument("unsupported DoH URI template expression");
        }
    }
    if ((method != doh_method::post && method != doh_method::get) || (method == doh_method::get && expression.empty())
        || input.find('#') != std::string::npos)
    {
        throw std::invalid_argument("DoH requires an HTTPS URI template");
    }
    std::size_t variable = 0;
    std::string expansion;
    if (method == doh_method::get)
    {
        if (expression == "{?dns}")
        {
            expansion = "?dns=";
        }
        else if (expression == "{&dns}")
        {
            expansion = "&dns=";
        }
        variable = brace + expansion.size();
        expansion += 'x'; // A safe placeholder to locate the DNS value after normalizing the target.
    }
    if (!expression.empty())
    {
        const auto path = input.find_first_of("/?", input.find("://") + 3);
        if (path == std::string::npos || path > brace)
        {
            if (expression != "{?dns}" || path != std::string::npos)
            {
                throw std::invalid_argument("DoH template varies the authority");
            }
        }
        input.replace(brace, expression.size(), expansion);
    }
    auto uri = http::http_url::parse_url(input);
    if (!uri.secure || uri.host.find_first_of("{}") != std::string::npos
        || uri.target.find_first_of("{}") != std::string::npos)
    {
        throw std::invalid_argument("invalid DoH URI template");
    }
    doh_endpoint result{std::move(uri), {}, {}};
    if (method == doh_method::get)
    {
        const auto start = input.find_first_of("/?", input.find("://") + 3);
        const auto position = variable - start + (input[start] == '?' ? 1 : 0);
        result.before = result.uri.target.substr(0, position);
        result.after = result.uri.target.substr(position + 1);
    }
    return result;
}

std::string base64url(std::string_view bytes)
{
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string encoded;
    unsigned bits = 0;
    unsigned pending = 0;
    for (const unsigned char byte : bytes)
    {
        pending = (pending << 8) | byte;
        bits += 8;
        while (bits >= 6)
        {
            bits -= 6;
            encoded.push_back(alphabet[(pending >> bits) & 63u]);
        }
    }
    if (bits)
    {
        encoded.push_back(alphabet[(pending << (6 - bits)) & 63u]);
    }
    return encoded;
}

std::vector<tcp::endpoint> system_bootstrap(const http::http_url::destination& uri)
{
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV | (uri.numeric ? AI_NUMERICHOST : 0);
    const auto service = std::to_string(uri.port);
    addrinfo* raw = nullptr;
    const auto status = ::getaddrinfo(uri.host.c_str(), service.c_str(), &hints, &raw);
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> addresses(raw, &::freeaddrinfo);
    std::vector<tcp::endpoint> servers;
    if (status == 0)
    {
        for (auto* entry = addresses.get(); entry; entry = entry->ai_next)
        {
            if (entry->ai_family == AF_INET || entry->ai_family == AF_INET6)
            {
                servers.push_back(
                    net::socket_endpoint<tcp::endpoint>(
                        entry->ai_addr,
                        static_cast<net::socket_address_length>(entry->ai_addrlen)
                    )
                );
            }
        }
    }
    if (servers.empty())
    {
        throw std::system_error(std::make_error_code(std::errc::host_unreachable), "DoH bootstrap");
    }
    return servers;
}

std::string_view trim(std::string_view input)
{
    const auto first = input.find_first_not_of(" \t");
    if (first == std::string_view::npos)
    {
        return {};
    }
    return input.substr(first, input.find_last_not_of(" \t") - first + 1);
}

std::optional<std::uint32_t> cache_seconds(std::string_view input)
{
    if (input.empty())
    {
        return {};
    }
    std::uint32_t value = 0;
    const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), value);
    if (end == input.data() + input.size())
    {
        if (error == std::errc::result_out_of_range)
        {
            return std::numeric_limits<std::uint32_t>::max();
        }
        if (error == std::errc{})
        {
            return value;
        }
    }
    return {};
}

void apply_http_freshness(wire::message& message, const http::header_map& headers)
{
    std::uint32_t age = 0;
    auto lifetime = std::numeric_limits<std::uint32_t>::max();
    for (const auto& field : headers)
    {
        if (ascii::iequals(field.name, "age"))
        {
            age = std::max(age, cache_seconds(trim(field.value)).value_or(0));
        }
        if (!ascii::iequals(field.name, "cache-control"))
        {
            continue;
        }
        std::string_view directives = field.value;
        while (!directives.empty())
        {
            const auto comma = directives.find(',');
            const auto directive = trim(directives.substr(0, comma));
            const auto equals = directive.find('=');
            const auto name = trim(directive.substr(0, equals));
            if (ascii::iequals(name, "no-store") || ascii::iequals(name, "no-cache"))
            {
                lifetime = 0;
            }
            else if (ascii::iequals(name, "max-age") && equals != std::string_view::npos)
            {
                auto value = trim(directive.substr(equals + 1));
                if (value.size() >= 2 && value.starts_with('"') && value.ends_with('"'))
                {
                    value = value.substr(1, value.size() - 2);
                }
                lifetime = std::min(lifetime, cache_seconds(value).value_or(0));
            }
            directives = comma == std::string_view::npos ? std::string_view{} : directives.substr(comma + 1);
        }
    }
    auto reduce = [&](std::uint32_t ttl)
    {
        const auto limit = std::min(ttl, lifetime);
        return limit > age ? limit - age : 0;
    };
    for (auto& rr : message.records)
    {
        rr.ttl = reduce(rr.ttl);
    }
    for (auto& soa : message.negative)
    {
        soa.ttl = reduce(soa.ttl);
    }
}

#ifdef PACE_DOH_HTTP2
using h2_transport = tls::stream;

tls::context h2_trust(const doh_endpoint& endpoint, const tls::config& settings)
{
    tls::context trust(tls::role::client, tls::trust_source::application);
    tls::tls_driver::configure_client(trust, settings);
    trust.set_alpn_protocols({"h2"});
    trust.set_hybrid_key_exchange(settings.hybrid);
    if (settings.key_log)
    {
        trust.set_key_log_callback(settings.key_log);
    }
    if (settings.insecure_skip_verify)
    {
        trust.insecure_skip_verify();
    }
    else
    {
        auto config = settings;
        tls::prepare_verification(config);
        trust.set_verify_callback(
            [config = std::move(config), name = endpoint.uri.host](auto certificates)
            {
                crypto::certificate_chain chain;
                chain.reserve(certificates.size());
                for (const auto& certificate : certificates)
                {
                    chain.emplace_back(certificate.begin(), certificate.end());
                }
                tls::authenticate(config, chain, name);
                return true;
            }
        );
    }
    return trust;
}

task<h2_transport> connect_h2(const tcp::endpoint& peer, const doh_endpoint& endpoint, const tls::config& settings)
{
    auto trust = h2_trust(endpoint, settings);
    auto socket = co_await tcp::connect(peer);
    tls::stream stream(std::move(socket), trust);
    co_await stream.handshake(endpoint.uri.host);
    if (stream.selected_protocol() != "h2")
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "DoH requires ALPN h2");
    }
    co_return stream;
}
#endif

#ifdef PACE_HAS_HTTP3
task<quic::connection> start_h3(
    const tcp::endpoint& peer,
    const doh_endpoint& endpoint,
    const tls::config& configuration
)
{
    auto settings = configuration;
    settings.alpn = {"h3"};
    return quic::quic_driver::dial(
        this_context(),
        settings,
        {peer.address, peer.port, peer.family, peer.scope_id},
        endpoint.uri.host
    );
}

task<http3::ready_transport> connect_h3(
    const tcp::endpoint& peer,
    const doh_endpoint& endpoint,
    const tls::config& settings
)
{
    auto connection = co_await start_h3(peer, endpoint, settings);
    if (connection.selected_protocol() != "h3")
    {
        throw std::system_error(std::make_error_code(std::errc::protocol_error), "DoH requires ALPN h3");
    }
    constexpr auto setup_budget = std::chrono::milliseconds(250);
    co_return co_await http3::open_control_streams(std::move(connection), deadline::after(setup_budget));
}
#endif

struct doh_session
{
#ifdef PACE_DOH_HTTP2
    std::optional<h2_transport> h2;
#endif
#ifdef PACE_HAS_HTTP3
    std::optional<http3::ready_transport> h3;
#endif
};

task<doh_session> dial(
    const tcp::endpoint& peer,
    const doh_endpoint& endpoint,
    tls::config config,
    [[maybe_unused]] bool prefer_h3
)
{
    doh_session session;
#if defined(PACE_HAS_HTTP3) && defined(PACE_DOH_HTTP2)
    if (prefer_h3 && !config.identity && config.version != tls::protocol_version::tls12)
    {
        channel<bool> changed(this_context(), 2);
        std::exception_ptr failures[2];
        std::exception_ptr verification_failure;
        auto contend = [&](auto connect, auto& winner, std::size_t index) -> task<void>
        {
            try
            {
                auto transport = co_await std::move(connect);
                if (!session.h3 && !session.h2)
                {
                    winner.emplace(std::move(transport));
                }
            }
            catch (const tls::wire::protocol_error& error)
            {
                failures[index] = std::current_exception();
                if (error.description == tls::wire::alert_description::bad_certificate)
                {
                    verification_failure = failures[index];
                }
            }
            catch (...)
            {
                failures[index] = std::current_exception();
            }
            changed.try_send(true);
        };
        auto race = [&](task_group& group) -> task<void>
        {
            (void)group.spawn(contend(connect_h3(peer, endpoint, config), session.h3, 0));
            (void)group.spawn(contend(connect_h2(peer, endpoint, config), session.h2, 1));
            (void)co_await changed.receive();
            if (!session.h3 && !session.h2)
            {
                (void)co_await changed.receive();
            }
            group.cancel();
        };
        co_await with_task_group(race);
        if (session.h3 || session.h2)
        {
            co_return session;
        }
        std::rethrow_exception(verification_failure ? verification_failure : failures[1]);
    }
#endif
#ifdef PACE_DOH_HTTP2
    session.h2.emplace(co_await connect_h2(peer, endpoint, config));
#else
    session.h3.emplace(co_await connect_h3(peer, endpoint, config));
#endif
    co_return session;
}

task<void> run_http(std::shared_ptr<http::pool_connection> pool, doh_session session)
{
    std::exception_ptr failure;
    try
    {
#ifdef PACE_HAS_HTTP3
        if (session.h3)
        {
            http3::limits limits;
            limits.max_body_bytes = 65535;
            co_await task_access::bind(http3::drive_pool(*pool, std::move(*session.h3), limits), pool->stop.token());
        }
#endif
#ifdef PACE_DOH_HTTP2
        if (
            session.h2
#ifdef PACE_HAS_HTTP3
            && !session.h3
#endif
        )
        {
            http2::limits limits;
            limits.max_body_bytes = 65535;
            co_await task_access::bind(http2::drive_pool(*pool, std::move(*session.h2), limits), pool->stop.token());
        }
#endif
    }
    catch (const http::protocol_error& error)
    {
        failure =
            std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::protocol_error), error.what()));
    }
    catch (...)
    {
        failure = std::current_exception();
    }
    pool->retired = true;
    pool->wake = {};
    for (const auto& job : pool->jobs)
    {
        if (!job->done)
        {
            job->fail(failure);
        }
    }
    pool->jobs.clear();
}

struct doh_slot
{
    explicit doh_slot(io_context& io)
        : connecting(io, 1)
    {
        connecting.try_send(1);
    }

    doh_slot(const doh_slot&) = delete;
    doh_slot& operator=(const doh_slot&) = delete;

    ~doh_slot()
    {
        if (pool)
        {
            pool->close();
        }
    }

    channel<int> connecting;
    std::shared_ptr<http::pool_connection> pool;
};

struct doh_driver
{
    doh_endpoint endpoint;
    tls::config config;
    doh_options options;
    std::map<std::string, doh_slot> servers;

    task<std::shared_ptr<http::pool_connection>> connection(
        doh_slot& slot,
        const tcp::endpoint& peer,
        std::chrono::milliseconds idle_timeout,
        deadline fallback_deadline
    )
    {
        (void)co_await slot.connecting.receive();

        connection_gate guard(slot.connecting);
        if (!slot.pool || slot.pool->retired)
        {
            auto retry = [&] { return dial(peer, endpoint, without_authentication(config), options.prefer_http3); };
            auto session = co_await establish(
                dial(peer, endpoint, config, options.prefer_http3),
                retry,
                !config.insecure_skip_verify,
                fallback_deadline
            );
            if (!session)
            {
                co_return nullptr;
            }
            auto& io = this_context();
            auto pool = std::make_shared<http::pool_connection>(io);
            pool->on_idle = [idle_timeout](http::pool_connection& idle)
            {
                if (idle.retired)
                {
                    idle.close();
                }
                else if (!idle.idle_since)
                {
                    idle.idle_since = std::chrono::steady_clock::now();
                    idle.idle_timer = idle.io.call_after(idle_timeout, [&idle] { idle.close(); });
                }
            };
            io.spawn(run_http(pool, std::move(*session)));
            slot.pool = std::move(pool);
        }
        co_return slot.pool;
    }

    task<std::optional<wire::message>> operator()(
        const tcp::endpoint& peer,
        const wire::question& q,
        bool strict_case,
        std::chrono::milliseconds idle_timeout,
        deadline fallback_deadline
    )
    {
        auto& slot = servers.try_emplace(endpoint_key(peer), this_context()).first->second;
        const auto query = wire::encrypted_question(q);
        http::request outgoing;
        outgoing.headers.push_back({"accept", std::string(media_type)});
        if (options.method == doh_method::get)
        {
            outgoing.method = "GET";
            outgoing.target = endpoint.before + base64url(query.packet) + endpoint.after;
        }
        else
        {
            outgoing.method = "POST";
            outgoing.target = endpoint.uri.target;
            outgoing.body = query.packet;
            outgoing.headers.push_back({"content-type", std::string(media_type)});
        }
        std::optional<http::response> response;
        for (bool retried = false;; retried = true)
        {
            auto pool = co_await connection(slot, peer, idle_timeout, fallback_deadline);
            if (!pool)
            {
                if (retried)
                {
                    throw std::system_error(std::make_error_code(std::errc::connection_reset), "DoH retry failed");
                }
                co_return std::nullopt;
            }
            auto job = std::make_shared<http::pool_request>(pool->io, std::move(outgoing), endpoint.uri.authority);
            pool->idle_timer.cancel();
            pool->idle_since.reset();
            pool->jobs.push_back(job);
            pool->notify();
            try
            {
                response = co_await job->reply.receive();
            }
            catch (...)
            {
                job->abandoned = true;
                pool->notify();
                throw;
            }
            if (job->reschedule && !retried)
            {
                pool->retire();
                pool->notify();
                outgoing = std::move(job->outgoing);
                continue;
            }
            if (job->failure)
            {
                try
                {
                    std::rethrow_exception(job->failure);
                }
                catch (const http::request_refused& error)
                {
                    throw std::system_error(std::make_error_code(std::errc::connection_reset), error.what());
                }
                catch (const http::protocol_error& error)
                {
                    throw std::system_error(std::make_error_code(std::errc::protocol_error), error.what());
                }
            }
            break;
        }
        if (!response)
        {
            throw std::system_error(std::make_error_code(std::errc::connection_reset), "DoH connection closed");
        }
        if (response->status < 200 || response->status >= 300
            || !ascii::iequals(trim(response->content_type), media_type))
        {
            throw std::system_error(std::make_error_code(std::errc::protocol_error), "invalid DoH HTTP response");
        }
        auto reply = encrypted_reply(response->body, query, strict_case);
        apply_http_freshness(reply, response->headers);
        co_return reply;
    }
};
} // namespace

std::shared_ptr<const transport> dns_over_https(
    std::string uri_template,
    tls::config configuration,
    doh_options options
)
{
    auto endpoint = parse_template(std::move(uri_template), options.method);
    const auto port = endpoint.uri.port;
    const auto fallback = fallback_port(options.profile, configuration, options.plaintext_port, port);
    if (configuration.version != tls::protocol_version::automatic
        && configuration.version != tls::protocol_version::tls12
        && configuration.version != tls::protocol_version::tls13)
    {
        throw std::invalid_argument("invalid DoH TLS version");
    }
#ifdef PACE_DOH_HTTP2
    if (!configuration.ech_configs.empty() || configuration.key_exchange_group || configuration.tls13_cipher
        || configuration.record_size_limit || configuration.request_ocsp || configuration.resume
        || configuration.on_ticket)
    {
        throw std::invalid_argument("TLS setting is unsupported by the DoH HTTP/2 adapter");
    }
    if (configuration.identity)
    {
        tls::context trust(tls::role::client, tls::trust_source::application);
        tls::tls_driver::configure_client(trust, configuration);
    }
#else
    if (configuration.identity || configuration.version == tls::protocol_version::tls12)
    {
        throw std::invalid_argument("DoH HTTP/3 requires TLS 1.3 and does not support client certificates");
    }
#endif
    auto bootstrap = std::make_shared<bootstrap_addresses>([uri = endpoint.uri] { return system_bootstrap(uri); });
    configuration.max_early_data = 0;
    return std::make_shared<transport>(transport{
        port,
        fallback,
        [endpoint, config = std::move(configuration), options] { return doh_driver{endpoint, config, options, {}}; },
        [bootstrap = std::move(bootstrap)] { return bootstrap->get(); }
    });
}
} // namespace pace::dns
