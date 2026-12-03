-- Build options for the libraries. Tests, examples, benchmarks, fuzzing and checks declare their own
-- options in their files.
option("cxxstandard", {default = "cxx20", values = {"cxx20", "cxx23", "cxxlatest"}, description = "C++ language standard (C++20 or newer)"})
option("modules", {default = false, showmenu = true, description = "Build the optional C++20 named module (import pace)"})
option("sanitizers", {default = false, description = "Enable AddressSanitizer and UndefinedBehaviorSanitizer"})
option("uring", {default = false, showmenu = true, description = "Build the optional Linux io_uring readiness backend (liburing)"})
option("profiling", {default = false, description = "Enable intrusive per-thread stage timings (diagnostics only)"})
option("fuzz", {default = "none", values = {"none", "libfuzzer", "replay"}, showmenu = true, description = "Build fuzz targets with libFuzzer (Clang) or a corpus replay driver"})
option("http_client", {default = true, showmenu = true, description = "Build the unified client when an HTTP protocol is enabled"})
option("http1", {default = true, showmenu = true, description = "Enable the HTTP/1.0 and HTTP/1.1 application module"})
option("websocket", {default = true, showmenu = true, description = "Enable the WebSocket application module"})
option("crypto", {default = "openssl", values = {"openssl", "aws-lc"}, showmenu = true, description = "Compile-time cryptographic provider"})
option("certificate_compression", {default = "none", values = {"none", "zlib", "brotli"}, showmenu = true, description = "Optional native TLS 1.3 certificate compression codec"})
option("tls", {default = false, showmenu = true, description = "Enable TLS/HTTPS streams"})
option("dns", {default = false, showmenu = true, description = "Enable the native asynchronous DNS resolver"})
option("quic", {default = false, showmenu = true, description = "Enable QUIC (also enabled by http3)"})
option("http2", {default = false, showmenu = true, description = "Enable HTTP/2 (enable tls for HTTPS)"})
option("http3", {default = false, showmenu = true, description = "Enable HTTP/3 and QUIC"})
option("proxy", {default = false, showmenu = true, description = "Enable SOCKS5 and outbound proxy chains"})
option("socks5_gssapi", {default = false, showmenu = true, description = "Enable Kerberos authentication for SOCKS5"})

-- Option checks run before package installation.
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
