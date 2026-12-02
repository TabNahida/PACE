local native_quic = (has_config("quic") or has_config("http3")) and get_config("quic_backend") == "native"
local native_tls = has_config("native_tls") or native_quic
-- Paths stay anchored to PACE when included by another project.
local pace_root = path.directory(os.scriptdir())

-- One library target per module. A module compiles only src/<module>/, installs only its own headers
-- (include/pace/<module>/ and the umbrella pace/<module>.hpp) and links only the modules it needs, so
-- `xmake build pace_tls` builds runtime, net and tls and nothing else.
local modules = {}

local function module_headers(name)
    add_headerfiles(path.join(pace_root, "include/(pace/" .. name .. "/**.hpp)"),
                    path.join(pace_root, "include/(pace/" .. name .. ".hpp)"))
end

target("pace_runtime")
    set_kind("static")
    add_files(path.join(pace_root, "src/runtime/*.cpp"))
    module_headers("runtime")
    add_includedirs(path.join(pace_root, "include"), {public = true})
    if has_config("uring") and is_plat("linux") then
        add_packages("liburing", {public = true})
        add_defines("PACE_HAS_IO_URING", {public = true})
    end
    if has_config("profiling") then add_defines("PACE_ENABLE_PROFILING", {public = true}) end
    if is_plat("windows", "mingw") then
        add_syslinks("ws2_32", "bcrypt", {public = true})
        add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX", "_WIN32_WINNT=0x0A00", {public = true})
    else
        add_syslinks("pthread", {public = true})
    end
    if is_plat("windows") then add_cxxflags("/utf-8") end
target_end()
table.insert(modules, "pace_runtime")

-- spec: files, deps (module names), packages, feature (defines PACE_HAS_<feature>), headers (extra
-- header directories this target installs), kind (default static).
local function module(name, spec)
    target("pace_" .. name)
        set_kind(spec.kind or "static")
        for _, pattern in ipairs(type(spec.files) == "table" and spec.files or {spec.files}) do
            add_files(path.join(pace_root, pattern))
        end
        module_headers(name)
        if name == "quic" then add_headerfiles(path.join(pace_root, "include/(pace/quic/detail/*.inc)")) end
        add_includedirs(path.join(pace_root, "include"), {public = true})
        for _, extra in ipairs(spec.headers or {}) do module_headers(extra) end
        for _, dependency in ipairs(spec.deps or {}) do add_deps("pace_" .. dependency, {public = true}) end
        for _, package_name in ipairs(spec.packages or {}) do add_packages(package_name, {public = true}) end
        for _, define in ipairs(spec.private_defines or {}) do add_defines(define) end
        for _, define in ipairs(spec.defines or {}) do add_defines(define, {public = true}) end
        for _, framework in ipairs(spec.frameworks or {}) do add_frameworks(framework, {public = true}) end
        for _, library in ipairs(spec.syslinks or {}) do add_syslinks(library, {public = true}) end
        if spec.feature then add_defines("PACE_HAS_" .. spec.feature, {public = true}) end
        if is_plat("windows") and spec.kind ~= "headeronly" then add_cxxflags("/utf-8") end
    target_end()
    table.insert(modules, "pace_" .. name)
end

-- Optional dependencies a module uses only when they were enabled.
local function when(enabled, ...)
    return enabled and {...} or {}
end

local function join(...)
    local result = {}
    for _, list in ipairs({...}) do
        for _, value in ipairs(list) do table.insert(result, value) end
    end
    return result
end

module("net", {files = "src/net/*.cpp", deps = {"runtime"}})
module("http", {files = "src/http/*.cpp", deps = {"net"}})
local crypto_package = get_config("crypto") == "aws-lc" and "aws-lc" or "openssl3"
if native_tls or has_config("tls") then
    module("crypto", {files = {"src/crypto/*.cpp","src/tls/client_hello.cpp"}, packages = {crypto_package}, feature = "CRYPTO",
                      frameworks = when(is_plat("macosx"), "Security", "CoreFoundation"),
                      syslinks = when(is_plat("windows", "mingw"), "crypt32")})
end
if native_tls then
    target("pace_tls_native")
        set_kind("static")
        for _, file in ipairs({"record", "handshake", "handshake12", "session", "ech", "ticket"}) do
            add_files(path.join(pace_root, "src/tls/" .. file .. ".cpp"))
        end
        local codec = get_config("certificate_compression")
        if codec and codec ~= "none" then
            add_defines("PACE_TLS_" .. codec:upper())
            add_packages(codec)
        end
        if is_plat("windows") then add_cxxflags("/utf-8") end
        add_defines("PACE_HAS_NATIVE_TLS", {public = true})
        module_headers("tls")
        add_deps("pace_crypto", "pace_net", {public = true})
    target_end()
    table.insert(modules, "pace_tls_native")
end
if has_config("tls") then
    module("tls", {files = "src/tls/tls.cpp", deps = {"net", "crypto"},
                   private_defines = when(native_tls, "PACE_HAS_NATIVE_TLS"), feature = "TLS"})
end
local proxy = has_config("proxy") or has_config("socks5_gssapi")
if has_config("dns") or proxy then
    module("dns", {files = "src/dns/*.cpp", deps = {"net"}, feature = "DNS",
                   frameworks = when(is_plat("macosx"), "SystemConfiguration", "CoreFoundation"),
                   syslinks = when(is_plat("windows", "mingw"), "iphlpapi", "advapi32")})
end
if has_config("quic") or has_config("http3") then
    local ngtcp2 = get_config("quic_backend") == "ngtcp2"
    local dual = native_tls and not ngtcp2 and not native_quic
    module("quic", {
        files = native_quic and {"src/quic/native_engine.cpp", "src/quic/transport/*.cpp", "src/quic/native/*.cpp"} or join({ngtcp2 and "src/quic/quic_ngtcp2.cpp" or "src/quic/quic_openssl.cpp"}, when(native_tls, "src/quic/native_handshake.cpp"), when(dual,"src/quic/quic_ngtcp2.cpp","src/quic/dispatch.cpp")),
        deps = join({"net"}, when(native_tls, "tls_native")),
        packages = native_quic and {} or (ngtcp2 or dual) and {"openssl3", "ngtcp2"} or {"openssl3"},
        defines = join(when(ngtcp2, "PACE_QUIC_NGTCP2"), when(native_quic, "PACE_QUIC_NATIVE")),
        private_defines = when(dual, "PACE_QUIC_DUAL_DRIVER"),
        feature = "QUIC",
    })
end
local outbound = when(proxy, "proxy")
local tls = when(has_config("tls"), "tls")
local dns = when(has_config("dns"), "dns")
if has_config("http2") then
    local nghttp2 = get_config("http2_backend") == "nghttp2"
    module("http2", {
        files = join({"src/http2/http2.cpp"}, when(not proxy, "src/http2/url.cpp"),
                     when(not nghttp2, "src/http2/native.cpp", "src/http2/hpack.cpp")),
        deps = join({"net", "http"}, tls, dns), packages = when(nghttp2, "nghttp2"),
        defines = when(nghttp2, "PACE_HTTP2_NGHTTP2"),
        feature = "HTTP2",
    })
end
if proxy then
    local gss = has_config("socks5_gssapi")
    -- Proxy-aware HTTP/2 and HTTP/3 URL adapters link both modules. The engines do not depend on proxy.
    module("proxy", {files = join({"src/proxy/*.cpp"}, when(has_config("http2"), "src/http2/url.cpp"),
                                  when(has_config("http3"), "src/http3/url.cpp")),
                     deps = join({"net", "dns", "http"}, tls, when(has_config("http2"), "http2"), when(has_config("http3"), "http3")),
                     feature = "PROXY", defines = when(gss, "PACE_HAS_SOCKS5_GSSAPI"),
                     frameworks = when(gss and is_plat("macosx"), "GSS"),
                     syslinks = join(when(gss and is_plat("linux"), "gssapi_krb5"),
                                     when(gss and is_plat("bsd"), "gssapi"),
                                     when(gss and is_plat("windows", "mingw"), "secur32"))})
end
if has_config("http1") then
    -- The gateway services stay in this target until P7: http::app's mount()/proxy() call them and
    -- the reverse proxy uses the HTTP/1 client, so a separate pace_gateway target would be circular.
    module("http1", {
        files = {"src/http1/*.cpp", "src/gateway/*.cpp"},
        headers = {"gateway"},
        deps = join({"net", "http"}, outbound, tls, dns, when(native_tls, "tls_native"), when(has_config("http2") and has_config("tls"), "http2")),
        feature = "HTTP1",
    })
end
if has_config("http3") then
    local nghttp3 = get_config("http3_backend") == "nghttp3"
    module("http3", {
        files = join({"src/http3/http3.cpp", "src/http3/backend.cpp"}, when(not proxy, "src/http3/url.cpp"),
                     nghttp3 and {"src/http3/nghttp3.cpp"} or {"src/http3/native.cpp", "src/http3/qpack.cpp"}),
        deps = join({"net", "http", "quic"}, dns), packages = when(nghttp3, "nghttp3"),
        defines = when(nghttp3, "PACE_HTTP3_NGHTTP3"), feature = "HTTP3",
    })
end
if has_config("http_client") and (has_config("http1") or has_config("http2") or has_config("http3")) then
    module("http_client", {files = "src/http_client/*.cpp",
        deps = join({"http", "net"}, when(has_config("http1"), "http1"), when(has_config("http2"), "http2"),
                    when(has_config("http3"), "http3"), dns, tls, outbound), feature = "HTTP_CLIENT"})
end
if has_config("dns") and native_tls then
    local doh_h2 = has_config("http2") and has_config("tls")
    local doh_h3 = has_config("http3")
    local doq = has_config("quic") or doh_h3
    module("dns_encrypted", {
        files = join({"src/dns_encrypted/dot.cpp"},
                     when(doh_h2 or doh_h3, "src/dns_encrypted/doh.cpp"), when(doq, "src/dns_encrypted/doq.cpp")),
        deps = join({"dns", "tls_native"}, when(doh_h2, "http2"), when(doh_h3, "http3"), when(doq, "quic")),
        defines = join(when(doh_h2 or doh_h3, "PACE_HAS_DOH"), when(doq, "PACE_HAS_DOQ")),
        private_defines = when(doh_h2, "PACE_DOH_HTTP2"),
        feature = "DNS_ENCRYPTED",
    })
end
if has_config("websocket") then
    module("websocket", {files = "src/websocket/*.cpp", deps = join({"net"}, outbound, tls, when(has_config("http2"), "http2"), when(has_config("http3"), "http3")), feature = "WEBSOCKET"})
end

-- Every enabled module: add_deps("pace").
target("pace")
    set_kind("headeronly")
    for _, name in ipairs(modules) do add_deps(name, {public = true}) end
    -- The aggregate header includes every enabled module, so it belongs to the target that links them all.
    add_headerfiles(path.join(pace_root, "include/(pace/pace.hpp)"))
target_end()
