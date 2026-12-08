local quic = has_config("quic") or has_config("http3")
local tls_enabled = has_config("tls") or quic
-- Fuzz targets. `--fuzz=libfuzzer` (Clang with libFuzzer) instruments PACE and links libFuzzer
-- with AddressSanitizer and UndefinedBehaviorSanitizer; `--fuzz=replay` builds the same targets with
-- a small driver that replays files, so any toolchain can run the corpus as a regression test.
-- The option itself and the instrumentation flags live in xmake.lua, because they must apply to
-- the library targets too.

-- Paths stay anchored to PACE when included by another project.
local pace_root = path.directory(os.scriptdir())
local mode = get_config("fuzz")
if mode == "libfuzzer" or mode == "replay" then
    local fuzzers = {header_map = "pace_http", http_capsule = "pace_http", http_fields = "pace_http",
                     proxy_protocol = "pace_net"}
    if has_config("proxy") or has_config("socks5_gssapi") then
        fuzzers.http_connect = "pace_proxy"
        fuzzers.proxy_config = "pace_proxy"
        fuzzers.connect_ip_capsule = "pace_proxy"
        for _, name in ipairs({"methods","password","request","udp","reassembly","gss"}) do
            fuzzers["socks_" .. name] = "pace_proxy"
        end
    end
    if has_config("dns") then
        fuzzers.dns_hosts = "pace_dns"
        fuzzers.dns_message = "pace_dns"
        fuzzers.dns_resolv_conf = "pace_dns"
        fuzzers.dns_encrypted = "pace_dns"
    end
    if has_config("http_client") and has_config("http3") then
        fuzzers.http_alt_svc = "pace_http_client"
    end
    if has_config("http1") then
        fuzzers.http1_server = "pace_http1"
        fuzzers.http1_client = "pace_http1"
        fuzzers.gateway_static = "pace_http1"
    end
    if has_config("http2") then
        fuzzers.http2_frame = "pace_http2"
        fuzzers.http2_hpack = "pace_http2"
        fuzzers.http2_server = "pace_http2"
        fuzzers.http2_client = "pace_http2"
    end
    if has_config("http3") and has_config("webtransport") then
        fuzzers.webtransport_capsule = "pace_webtransport"
    end
    if has_config("http3") then
        fuzzers.http3_frame = "pace_http3"
        fuzzers.http3_qpack = "pace_http3"
        fuzzers.http3_server = "pace_http3"
    end
    if has_config("websocket") then
        fuzzers.websocket_server = "pace_websocket"
        fuzzers.websocket_handshake = "pace_websocket"
        fuzzers.websocket_client = "pace_websocket"
    end
    if tls_enabled then fuzzers.tls_client_hello = "pace_tls" end
    if tls_enabled then
        if quic then
            fuzzers.quic_wire = "pace_quic"
            fuzzers.quic_packet = "pace_quic"
        end
        fuzzers.tls_record = "pace_tls"
        fuzzers.tls_ech = "pace_tls"
        fuzzers.tls_certificate = "pace_tls"
        fuzzers.tls_certificate_request = "pace_tls"
        fuzzers.tls_server_handshake = "pace_tls"
        fuzzers.tls_client_handshake = "pace_tls"
        fuzzers.tls_ocsp = "pace_crypto"
        fuzzers.crypto_keys = "pace_crypto"
        -- Without a codec the decoders are not compiled, so the target needs --certificate_compression.
        if (get_config("certificate_compression") or "none") ~= "none" then
            fuzzers.tls_certificate_compression = "pace_tls"
        end
    end
    for name, dependency in pairs(fuzzers) do
        target("pace_fuzz_" .. name)
            set_kind("binary")
            set_default(true)
            add_files(path.join(pace_root, "tests/fuzz", name .. ".cpp"))
            add_includedirs(path.join(pace_root, "tests"))
            if name == "http_connect" or name == "socks_gss" or name == "http_capsule" or name == "proxy_protocol" or name == "http1_client"
                or name == "webtransport_capsule" or name == "connect_ip_capsule" then
                add_includedirs(path.join(pace_root, "src"))
            end
            if name == "tls_certificate_compression" then
                -- The decoder glue in tls/certificate_compression.hpp follows the library's codec defines.
                local ids = {}
                for _, codec in ipairs(get_config("certificate_compression"):split(",", {plain = true})) do
                    add_defines("PACE_TLS_" .. codec:upper())
                    table.insert(ids, ({zlib = "1", brotli = "2", zstd = "3"})[codec])
                end
                add_defines("PACE_TLS_CERTIFICATE_CODECS=" .. table.concat(ids, ","))
            end
            add_deps(dependency)
            if mode == "libfuzzer" then
                add_ldflags("-fsanitize=fuzzer", {force = true})
            else
                add_files(path.join(pace_root, "tests/fuzz/standalone_main.cpp"))
            end
            set_rundir(pace_root)
            -- `xmake test` replays the seed corpus in both modes.
            -- `-runs=0` makes libFuzzer execute the corpus once instead of fuzzing.
            local corpus = path.join(pace_root, "tests/fuzz/corpus", name)
            if mode == "replay" then
                -- Return the replay driver's seed and watchdog output before the CI step times out.
                add_tests("corpus", {runargs = {corpus}, run_timeout = 15000})
            else
                add_tests("corpus", {runargs = {"-runs=0", corpus}})
            end
        target_end()
    end
end
