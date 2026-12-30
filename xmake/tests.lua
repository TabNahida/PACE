local quic = has_config("quic") or has_config("http3")
local tls_enabled = has_config("tls") or quic
local p2p = has_config("p2p") or has_config("webrtc")
option("tests", {default = true, showmenu = true, description = "Build correctness tests"})
option("libssl_test_peers", {default = true, showmenu = true,
                            description = "Enable test-only libssl peers and diagnostics when tests are built"})

-- Paths stay anchored to PACE when included by another project.
local pace_root = path.directory(os.scriptdir())
-- The xmake package that provides libcrypto for the selected crypto option.
local crypto_package = ({["aws-lc"] = "aws-lc", openssl4 = "openssl4"})[get_config("crypto")] or "openssl3"
-- doctest is a test-only dependency; the libraries never link it.
if has_config("tests") then add_requires("doctest 2.5.3") end

-- Every test executable shares one doctest main() with a per-test-case watchdog.
local function use_doctest()
    add_files(path.join(pace_root, "tests/support/main.cpp"))
    add_includedirs(path.join(pace_root, "tests"))
    add_packages("doctest")
    add_defines("PACE_TEST_ROOT=\"" .. path.join(pace_root, "tests"):gsub("\\", "/") .. "\"")
end

-- Tests live in tests/<module>/<name>_tests.cpp.
local test_modules = {
    runtime = "runtime", backend = "runtime", structured = "runtime", handles = "runtime", signal = "runtime",
    cross_context = "runtime", file_watch = "runtime", version = "runtime",
    proxy = "proxy", network = "net", udp = "net", direct_client = "net", any_stream = "net",
    p2p = "p2p", webrtc = "webrtc", crypto = "crypto", native = "tls", tls = "tls", dns = "dns", quic = "quic",
    unified_client = "http", http_extended = "http1", http_services = "gateway", http_app = "gateway",
    customization = "customization",
    http2 = "http2", http3 = "http3", websocket = "websocket", webtransport = "webtransport",
}
local function test_file(name)
    return path.join(pace_root, "tests", test_modules[name], name .. "_tests.cpp")
end

if has_config("tests") then
    if has_config("modules") then
        target("pace_module_tests")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/modules/module_tests.cpp"), path.join(pace_root, "tests/modules/module_headers.cpp"),
                      path.join(pace_root, "tests/modules/single_module.cpp"),
                      path.join(pace_root, "tests/modules/module_version.cpp"))
            add_deps("pace_module")
            set_rundir(pace_root)
            add_tests("default")
        target_end()
        -- The import program of tutorial chapter 1, exactly as the page shows it (scripts/check_snippets.py).
        target("chapter01_module")
            set_kind("binary")
            add_files(path.join(pace_root, "examples/tutorials/01_module.cpp"))
            add_deps("pace_module")
            add_tests("default", {pass_outputs = "42\n"})
        target_end()
    end
    local test_names = {
        "runtime", "backend", "network", "udp", "direct_client", "any_stream", "structured", "handles", "file_watch", "signal", "cross_context",
        "version"
    }
    if has_config("proxy") or has_config("socks5_gssapi") then table.insert(test_names, "proxy") end
    -- The custom implementation of every customization point the build has, as the reference page shows them.
    table.insert(test_names, "customization")
    if has_config("http1") or has_config("http2") or has_config("http3") then table.insert(test_names, "unified_client") end
    if has_config("http1") then
        table.insert(test_names, "http_extended")
        table.insert(test_names, "http_services")
        table.insert(test_names, "http_app")
    end
    if p2p then table.insert(test_names, "p2p") end
    if has_config("webrtc") then table.insert(test_names, "webrtc") end
    if has_config("websocket") then table.insert(test_names, "websocket") end
    if tls_enabled then
        table.insert(test_names, "crypto")
        table.insert(test_names, "native")
    end
    if tls_enabled then table.insert(test_names, "tls") end
    if has_config("http2") then table.insert(test_names, "http2") end
    if has_config("dns") then table.insert(test_names, "dns") end
    if has_config("quic") or has_config("http3") then table.insert(test_names, "quic") end
    if has_config("http3") then table.insert(test_names, "http3") end
    if has_config("http3") and has_config("webtransport") then table.insert(test_names, "webtransport") end
    for _, name in ipairs(test_names) do
        target("pace_" .. name .. "_tests")
            set_kind("binary")
            add_files(test_file(name))
            if name == "webrtc" then
                add_files(path.join(pace_root, "tests/webrtc/dtls_tests.cpp"))
                add_files(path.join(pace_root, "tests/webrtc/sctp_tests.cpp"))
            end
            if name == "crypto" then
                add_files(path.join(pace_root, "tests/crypto/primitives_tests.cpp"))
                if get_config("mldsa_backend") == "botan" then add_defines("PACE_MLDSA_BOTAN") end
            end
            if name == "runtime" then
                add_files(path.join(pace_root, "tests/runtime/base64_tests.cpp"))
                add_defines('PACE_TEST_RESOURCE_PROFILE="' .. (get_config("resource_profile") or "throughput") .. '"')
                on_config(function (target)
                    if target:has_cxxflags("-fcoro-aligned-allocation") then
                        target:add("cxxflags", "-fcoro-aligned-allocation", {force = true})
                        target:add("defines", "PACE_TEST_ALIGNED_COROUTINES")
                    end
                end)
            end
            if name == "structured" then
                add_files(path.join(pace_root, "tests/runtime/sync_tests.cpp"))
            end
            if name == "network" then
                add_files(path.join(pace_root, "tests/net/address_tests.cpp"), path.join(pace_root, "tests/net/local_tests.cpp"))
            end
            if name == "http_app" and is_plat("windows") then
                -- MSVC ARM64 exceeds the standard COFF section limit in http_app_tests.cpp.
                add_cxxflags("/bigobj")
            end
            if name == "http_services" then
                -- MSVC ARM64 exceeds the standard COFF section limit in acceptance_tests.cpp.
                if is_plat("windows") then add_cxxflags("/bigobj") end
                add_files(path.join(pace_root, "tests/gateway/routed_proxy_tests.cpp"))
                add_files(path.join(pace_root, "tests/gateway/http1_connection_tests.cpp"))
                add_files(path.join(pace_root, "tests/gateway/middleware_tests.cpp"))
                add_files(path.join(pace_root, "tests/gateway/edge_tests.cpp"), path.join(pace_root, "tests/gateway/acceptance_tests.cpp"))
                add_includedirs(path.join(pace_root, "src"))
            end
            if name == "http_extended" then
                -- MSVC ARM64 exceeds the standard COFF section limit in http_extended_tests.cpp.
                if is_plat("windows") then add_cxxflags("/bigobj") end
                add_files(path.join(pace_root, "tests/http1/forward_proxy_tests.cpp"))
                add_files(path.join(pace_root, "tests/http1/any_stream_client_tests.cpp"))
            end
            if name == "dns" then
                add_files(path.join(pace_root, "tests/dns/custom_transport_tests.cpp"))
            end
            if name == "http2" then
                -- MSVC ARM64 exceeds the standard COFF section limit in http2_tests.cpp.
                if is_plat("windows") then add_cxxflags("/bigobj") end
                add_files(path.join(pace_root, "tests/http2/native_tests.cpp"))
            end
            if name == "http3" then
                add_files(path.join(pace_root, "tests/http3/native_tests.cpp"), path.join(pace_root, "tests/http3/handoff_tests.cpp"))
            end
            if name == "quic" then
                -- MSVC ARM64 exceeds the standard COFF section limit in engine_tests.cpp.
                if is_plat("windows") then add_cxxflags("/bigobj") end
                add_files(path.join(pace_root, "tests/quic/wire_tests.cpp"), path.join(pace_root, "tests/quic/engine_tests.cpp"),
                          path.join(pace_root, "tests/quic/core_tests.cpp"),
                          path.join(pace_root, "tests/quic/load_balancer_tests.cpp"), path.join(pace_root, "tests/quic/resumption_peer.cpp"),
                          path.join(pace_root, "tests/quic/workers_tests.cpp"))
            end
            if name == "proxy" then
                add_files(path.join(pace_root, "tests/proxy/connect_udp_tests.cpp"), path.join(pace_root, "tests/proxy/connect_ip_tests.cpp"),
                          path.join(pace_root, "tests/proxy/transport_tests.cpp"), path.join(pace_root, "tests/proxy/server_tests.cpp"))
                add_includedirs(path.join(pace_root, "src"))
            end
            if name == "native" then
                add_files(path.join(pace_root, "tests/tls/fingerprint_tests.cpp"),
                          path.join(pace_root, "tests/tls/server_answer_tests.cpp"),
                          path.join(pace_root, "tests/tls/robustness_tests.cpp"),
                          path.join(pace_root, "tests/tls/post_handshake_auth_tests.cpp"),
                          path.join(pace_root, "tests/tls/server_hooks_tests.cpp"),
                          path.join(pace_root, "tests/tls/leave_direction_tests.cpp"))
                -- The tests expect what the library decodes: RFC 8879 IDs of the compiled codecs.
                local compression = get_config("certificate_compression")
                if compression and compression ~= "none" then
                    local ids = {}
                    for _, codec in ipairs(compression:split(",", {plain = true})) do
                        table.insert(ids, ({zlib = "1", brotli = "2", zstd = "3"})[codec])
                        -- Tests of the codec glue include tls/certificate_compression.hpp.
                        add_defines("PACE_TLS_" .. codec:upper())
                    end
                    add_defines("PACE_TLS_CERTIFICATE_CODECS=" .. table.concat(ids, ","))
                end
            end
            if name == "native" and has_config("libssl_test_peers") then
                add_defines("PACE_TEST_LIBSSL")
                add_packages(crypto_package)
            end
            use_doctest()
            add_deps("pace")
            if name == "network" and not has_config("http1") then add_defines("PACE_CORE_ONLY_TESTS") end
            if name == "backend" and is_plat("linux") then
                add_defines("PACE_TEST_WRAP_EPOLL")
                add_ldflags("-Wl,--wrap=epoll_ctl", {force = true})
            end
            if name == "backend" and is_plat("linux") and has_config("uring") then
                add_ldflags("-Wl,--wrap=io_uring_submit", "-Wl,--wrap=io_uring_queue_init_params",
                            "-Wl,--wrap=io_uring_get_events", "-Wl,--wrap=getpid", "-Wl,--wrap=madvise", {force = true})
            end
            set_rundir(pace_root)
            if name == "http_app" and is_plat("windows") then
                -- Include each worker and handoff test name in the verbose CI log.
                add_tests("default", {runargs = {"--duration=true"}})
            else
                add_tests("default")
            end
        target_end()
    end
    -- SSL_CERT_FILE points at a missing bundle, so the platform has no roots. The
    -- application trust path must still perform real verified handshakes.
    if has_config("tls") and is_plat("linux") then
        target("pace_tls_trust_failure_tests")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/tls/tls_trust_failure_tests.cpp"))
            use_doctest()
            add_deps("pace_tls")
            set_rundir(pace_root)
            add_tests("default")
        target_end()
    end
    if has_config("tls") and has_config("libssl_test_peers") and get_config("crypto") ~= "aws-lc" then
        -- Independent dependency probe: no PACE transport or coroutine code.
        target("pace_openssl_diagnostic")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/tls/openssl_diagnostic.cpp"))
            add_packages(crypto_package)
            if is_plat("windows", "mingw") then
                add_syslinks("dbghelp")
            end
            if is_plat("windows") then
                add_cxxflags("/utf-8")
                set_symbols("debug")
                add_ldflags("/DEBUG", "/MAP", {force = true})
            end
            set_rundir(pace_root)
            add_tests("default")
        target_end()
    end
end

-- External interop peers (curl, openssl s_client, h2spec...) run against this server; see
-- tests/interop/run_interop.py. It is built with the tests but is not a test itself.
if has_config("tests") then
    if has_config("proxy") or has_config("socks5_gssapi") then
        target("pace_proxy_peer")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/interop/proxy_peer.cpp"))
            add_deps("pace_proxy")
        target_end()
    end
    if has_config("dns") then
        target("pace_dns_client")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/interop/dns_client.cpp"))
            add_deps(tls_enabled and "pace_dns_encrypted" or "pace_dns")
        target_end()
    end
    if tls_enabled then
        target("pace_native_tls_client")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/interop/native_tls_client.cpp"))
            add_deps("pace_tls")
        target_end()
        target("pace_bogo_shim")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/interop/bogo_shim.cpp"))
            add_deps("pace_tls")
        target_end()
    end
    if has_config("http2") then
        target("pace_http2_client")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/interop/pace_http2_client.cpp"))
            add_deps("pace_http2")
            if has_config("proxy") or has_config("socks5_gssapi") then add_deps("pace_proxy") end
        target_end()
    end
    if has_config("http1") and has_config("http2") then
        target("pace_edge_peer")
            set_kind("binary")
            add_files(path.join(pace_root, "tests/interop/edge_peer.cpp"))
            add_deps("pace")
        target_end()
    end
    target("pace_interop_server")
        set_kind("binary")
        add_files(path.join(pace_root, "tests/interop/pace_interop_server.cpp"))
        add_deps("pace")
    target_end()
end

if has_config("tests") and is_plat("windows") then
    target("pace_iocp_diagnostic")
        set_kind("binary")
        add_files(path.join(pace_root, "tests/runtime/iocp_diagnostic.cpp"))
        add_syslinks("ws2_32")
        add_tests("default")
    target_end()
end

if has_config("tests") and p2p then
    target("pace_p2p_peer")
        set_kind("binary")
        set_default(false)
        add_files(path.join(pace_root, "tests/interop/p2p_peer.cpp"))
        add_deps("pace_p2p")
    target_end()
end

if has_config("tests") and has_config("webrtc") then
    target("pace_webrtc_peer")
        set_kind("binary")
        set_default(false)
        add_files(path.join(pace_root, "tests/interop/webrtc_peer.cpp"))
        add_deps("pace_webrtc")
    target_end()
end

if has_config("tests") and has_config("http3") and not is_plat("windows") then
    target("pace_quic_interop_endpoint")
        set_kind("binary")
        add_files(path.join(pace_root, "tests/interop/quic/endpoint.cpp"))
        add_deps("pace_http3")
    target_end()
end


if has_config("tests") and has_config("http3") and has_config("webtransport") then
    target("pace_webtransport_peer")
        set_kind("binary")
        add_files(path.join(pace_root, "tests/interop/webtransport_peer.cpp"))
        add_deps("pace")
    target_end()
end

if has_config("tests") and has_config("http3") and (has_config("proxy") or has_config("socks5_gssapi")) then
    target("pace_masque_peer")
        set_kind("binary")
        add_files(path.join(pace_root, "tests/interop/masque_peer.cpp"))
        add_deps("pace_proxy")
    target_end()
    target("pace_connect_ip_peer")
        set_kind("binary")
        add_files(path.join(pace_root, "tests/interop/connect_ip_peer.cpp"))
        add_deps("pace")
    target_end()
end
