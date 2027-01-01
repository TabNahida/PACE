-- Build options for the libraries. Tests, examples, benchmarks, fuzzing and checks declare their own
-- options in their files.
option("cxxstandard", {default = "cxx20", values = {"cxx20", "cxx23", "cxxlatest"}, description = "C++ language standard (C++20 or newer)"})
option("modules", {default = false, showmenu = true, description = "Build the optional C++20 named module (import pace)"})
option("sanitizers", {default = false, description = "Enable AddressSanitizer and UndefinedBehaviorSanitizer"})
option("uring", {default = false, showmenu = true, description = "Build the optional Linux io_uring socket backend (liburing)"})
option("profiling", {default = false, description = "Enable intrusive per-thread stage timings (diagnostics only)"})
option("fuzz", {default = "none", values = {"none", "libfuzzer", "replay"}, showmenu = true, description = "Build fuzz targets with libFuzzer (Clang) or a corpus replay driver"})
option("http_client", {default = true, showmenu = true, description = "Build the unified client when an HTTP protocol is enabled"})
option("http_request_cache", {default = true, showmenu = true, description = "Allow reuse of decoded request fields and response framing"})
option("http_regex", {default = false, showmenu = true, description = "Enable HTTP regex routes and inline parameter constraints with RE2"})
option("http1", {default = true, showmenu = true, description = "Enable the HTTP/1.0 and HTTP/1.1 application module"})
option("websocket", {default = true, showmenu = true, description = "Enable the WebSocket application module"})
option("p2p", {default = false, showmenu = true, description = "Standalone UDP ICE, TURN/UDP and direct TCP peers"})
option("webrtc", {default = false, showmenu = true, description = "Experimental WebRTC signaling, ICE, DTLS 1.2 and SCTP DataChannels"})
option("webtransport", {default = true, showmenu = true, description = "Enable WebTransport over HTTP/3 when http3 is enabled"})
option("mldsa_backend", {default = "native", values = {"native", "botan"}, showmenu = true, description = "Provider for deterministic ML-DSA-65 signing only"})
option("crypto", {default = "openssl", values = {"openssl", "openssl4", "aws-lc"}, showmenu = true, description = "Compile-time cryptographic provider"})
option("tls", {default = false, showmenu = true, description = "Enable TLS/HTTPS streams"})
option("dns", {default = false, showmenu = true, description = "Enable the native asynchronous DNS resolver"})
option("quic", {default = false, showmenu = true, description = "Enable QUIC (also enabled by http3)"})
option("http2", {default = false, showmenu = true, description = "Enable HTTP/2 (enable tls for HTTPS)"})
option("http3", {default = false, showmenu = true, description = "Enable HTTP/3 and QUIC"})
option("proxy", {default = false, showmenu = true, description = "Enable SOCKS5 and outbound proxy chains"})
option("socks5_gssapi", {default = false, showmenu = true, description = "Enable Kerberos authentication for SOCKS5"})

-- Option checks run before package installation.
option("resource_profile")
    set_default("throughput")
    set_values("throughput", "low-memory", "low-cpu", "balanced")
    set_showmenu(true)
    set_description("Default resource profile for contexts and worker runtimes")
    before_check(function ()
        import("core.project.config")
        local profile = config.get("resource_profile") or "throughput"
        if profile ~= "throughput" and profile ~= "low-memory" and profile ~= "low-cpu" and profile ~= "balanced" then
            raise("unknown resource profile " .. tostring(profile) .. " (expected throughput, low-memory, low-cpu or balanced)")
        end
    end)
option_end()

option("certificate_compression")
    set_default("none")
    set_showmenu(true)
    set_description("TLS 1.3 certificate compression codecs: none, or zlib, brotli and zstd separated by commas in the server's order of preference")
    before_check(function ()
        import("core.project.config")
        local value = config.get("certificate_compression") or "none"
        if value == "none" then
            return
        end
        local seen = {}
        for _, codec in ipairs(value:split(",", {plain = true})) do
            if codec ~= "zlib" and codec ~= "brotli" and codec ~= "zstd" then
                raise("--certificate_compression takes none or a comma-separated list of zlib, brotli and zstd, not " .. value)
            end
            if seen[codec] then
                raise("--certificate_compression lists " .. codec .. " twice")
            end
            seen[codec] = true
        end
    end)
option_end()

for _, protocol in ipairs({"quic", "http2", "http3"}) do
    local removed = protocol .. "_backend"
    option(removed)
        set_default("")
        set_showmenu(true)
        set_description("Removed. Use --" .. protocol .. "=y.")
        before_check(function ()
            import("core.base.option")
            import("core.project.config")
            if option.options()[removed] ~= nil or (config.get(removed) or "") ~= "" then
                raise("--" .. removed .. " was removed; enable the built-in implementation with --" ..
                      protocol .. "=y and omit --" .. removed)
            end
        end)
    option_end()
end

option("native_tls")
    set_default("")
    set_showmenu(true)
    set_description("Removed. Use --tls=y.")
    before_check(function ()
        import("core.base.option")
        import("core.project.config")
        if option.options().native_tls ~= nil or (config.get("native_tls") or "") ~= "" then
            raise("--native_tls was removed; enable PACE TLS with --tls=y and omit --native_tls")
        end
    end)
option_end()
