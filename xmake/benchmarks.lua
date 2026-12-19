option("benchmarks", {default = false, showmenu = true, description = "Build fair TCP benchmarks against standalone Asio and libuv"})
option("components", {default = false, showmenu = true, description = "Build PACE component microbenchmarks without external dependencies"})
option("scaling", {default = false, showmenu = true, description = "Build PACE worker/execution scaling benchmark without external dependencies"})
option("protocol_benchmarks", {default = false, showmenu = true, description = "Build enabled TLS, HTTP and WebSocket protocol probes (local performance measurements)"})

if has_config("benchmarks") then add_requires("asio 1.34.2", "libuv 1.52.1") end

-- Paths stay anchored to PACE when included by another project.
local pace_root = path.directory(os.scriptdir())
if has_config("protocol_benchmarks") then
    if is_plat("linux", "macosx") and has_config("tls") and has_config("http1")
        and has_config("http2") and has_config("http3") then
        target("pace_external_peer")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/results/external-2026-12/pace_peer.cpp"))
            add_deps("pace_http1", "pace_http2", "pace_http3")
            if has_config("websocket") then add_deps("pace_websocket") end
        target_end()
    end
    if has_config("dns") then
        target("pace_dns_lookup")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/dns_lookup.cpp"))
            add_deps("pace_dns")
        target_end()
    end
    if (has_config("tls") or has_config("quic") or has_config("http3")) then
        target("pace_cpu_stealing")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/cpu_stealing.cpp"))
            add_deps("pace_crypto")
        target_end()
        target("pace_tls_memory_bench")
            set_kind("binary")
            set_rundir(pace_root)
            add_files(path.join(pace_root, "benchmarks/tls_memory.cpp"))
            add_defines("PACE_BENCH_NATIVE")
            add_deps("pace_tls")
        target_end()
        target("pace_tls_provider_bench")
            set_kind("binary")
            set_rundir(pace_root)
            add_files(path.join(pace_root, "benchmarks/tls_provider_cost.cpp"))
            add_deps("pace_crypto")
        target_end()
    end
    if (has_config("tls") or has_config("quic") or has_config("http3")) then
        target("pace_tls_bench")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/tls_handshake.cpp"))
            add_deps("pace_tls")
        target_end()
    end
    if has_config("quic") or has_config("http3") then
        target("pace_cpu_hotpaths")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/cpu_hotpaths.cpp"))
            add_deps("pace_http", "pace_quic")
            if has_config("http1") then add_deps("pace_http1") end
        target_end()
    end
    if is_plat("linux", "macosx") and (has_config("quic") or has_config("http3")) then
        target("pace_relay_buffers")
            set_kind("binary")
            set_rundir(pace_root)
            add_files(path.join(pace_root, "benchmarks/relay_buffers.cpp"))
            add_deps("pace_quic", "pace_tls", "pace_net")
        target_end()
        target("pace_quic_transport")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/quic_transport.cpp"))
            add_deps("pace_quic")
        target_end()
    end
    if has_config("http2") or has_config("http3") then
        target("pace_protocol_multiplex")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/protocol_multiplex.cpp"))
            if has_config("http2") then add_deps("pace_http2") end
            if has_config("http3") then add_deps("pace_http3") end
            if has_config("tls") then add_deps("pace_tls") end
        target_end()
    end
    if has_config("http1") then
        target("pace_gateway_components")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/gateway_components.cpp"))
            add_deps("pace_http1")
        target_end()
        target("pace_http_gateway")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/http_gateway.cpp"))
            add_deps("pace_http1")
        target_end()
        if is_plat("linux") then
            target("pace_http_load")
                set_kind("binary")
                add_files(path.join(pace_root, "benchmarks/http_load.cpp"))
            target_end()
        end
        target("pace_http_close_probe")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/http_close.cpp"))
            add_deps("pace_http1")
        target_end()
    end
    if has_config("websocket") then
        target("pace_websocket_bench")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/websocket_bench.cpp"))
            add_deps("pace_websocket")
        target_end()
    end
end
if has_config("scaling") then
    if is_plat("linux") then
        target("pace_socket_throughput")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/socket_throughput.cpp"))
            add_deps("pace_net")
            if has_config("proxy") or has_config("socks5_gssapi") then
                add_defines("PACE_BENCH_PROXY")
                add_deps("pace_proxy")
            end
        target_end()
    end
    target("pace_scaling")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/scaling_bench.cpp"))
        add_deps("pace_net")
    target_end()
    target("pace_net_hotpaths")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/net_hotpaths.cpp"))
        add_deps("pace_net")
    target_end()
end
if has_config("benchmarks") then
    target("pace_bench")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/echo_bench.cpp"))
        add_deps("pace_net")
        add_packages("asio", "libuv")
        if is_plat("windows", "mingw") then add_syslinks("psapi") end
        add_defines("PACE_HAS_ASIO", "PACE_HAS_LIBUV", "ASIO_STANDALONE")
    target_end()
end
if has_config("components") then
    target("pace_profile_wakeups")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/profile_wakeups.cpp"))
        add_deps("pace_runtime")
    target_end()
    if is_plat("linux", "macosx") then
        target("pace_profile_udp")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/profile_udp.cpp"))
            add_deps("pace_net")
        target_end()
        target("pace_profile_udp_parked")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/profile_udp_parked.cpp"))
            add_deps("pace_net")
        target_end()
        if has_config("tls") or has_config("quic") or has_config("http3") then
            target("pace_profile_tls")
                set_kind("binary")
                set_rundir(pace_root)
                add_files(path.join(pace_root, "benchmarks/profile_tls.cpp"))
                add_deps("pace_tls")
            target_end()
        end
        if has_config("websocket") then
            target("pace_profile_websocket")
                set_kind("binary")
                add_files(path.join(pace_root, "benchmarks/profile_websocket.cpp"))
                add_deps("pace_websocket")
            target_end()
        end
        if has_config("http2") then
            target("pace_profile_h2")
                set_kind("binary")
                add_files(path.join(pace_root, "benchmarks/profile_h2.cpp"))
                add_deps("pace_http2")
            target_end()
        end
    end
    if has_config("dns") then
        target(has_config("profiling") and "pace_profile_dns" or "pace_profile_dns_cpu")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/profile_dns.cpp"))
            add_deps("pace_dns")
        target_end()
    end
    if has_config("http1") then
        target(has_config("profiling") and "pace_profile_http_idle" or "pace_profile_http1")
            set_kind("binary")
            add_files(path.join(pace_root, "benchmarks/profile_http_idle.cpp"))
            add_deps("pace_http1")
        target_end()
    end
    target("pace_resource_profiles")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/resource_profiles.cpp"))
        add_includedirs(path.join(pace_root, "src"))
        add_deps("pace_runtime")
    target_end()
    target("pace_inbox_allocations")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/inbox_allocations.cpp"))
        add_deps("pace_runtime")
    target_end()
    target("pace_router_bench")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/router_bench.cpp"))
        add_deps("pace_http")
    target_end()
    target("pace_components")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/components_bench.cpp"))
        add_deps("pace_net")
    target_end()
    target("pace_runtime_hotpaths")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/runtime_hotpaths.cpp"))
        add_deps("pace_net")
    target_end()
    target("pace_cross_context")
        set_kind("binary")
        add_files(path.join(pace_root, "benchmarks/cross_context_bench.cpp"))
        add_deps("pace_runtime")
    target_end()
end
