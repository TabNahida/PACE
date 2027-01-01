local quic = has_config("quic") or has_config("http3")
local tls_enabled = has_config("tls") or quic
local p2p = has_config("p2p") or has_config("webrtc")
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
    -- The runtime library defines pace::version(), so it installs the header that declares it.
    add_headerfiles(path.join(pace_root, "include/(pace/version.hpp)"))
    add_includedirs(path.join(pace_root, "include"), {public = true})
    if has_config("uring") and is_plat("linux") then
        add_packages("liburing", {public = true})
        add_defines("PACE_HAS_IO_URING", {public = true})
    end
    if has_config("profiling") then add_defines("PACE_ENABLE_PROFILING", {public = true}) end
    if get_config("resource_profile") == "low-memory" then
        add_defines("PACE_DEFAULT_LOW_MEMORY")
    elseif get_config("resource_profile") == "low-cpu" then
        add_defines("PACE_DEFAULT_LOW_CPU")
    elseif get_config("resource_profile") == "balanced" then
        add_defines("PACE_DEFAULT_BALANCED")
    end
    if is_plat("windows", "mingw") then
        add_syslinks("ws2_32", "bcrypt", {public = true})
        add_defines("WIN32_LEAN_AND_MEAN", "NOMINMAX", "_WIN32_WINNT=0x0A00", {public = true})
    elseif not is_plat("android") then
        -- Bionic's libc includes the threads API; the NDK has no separate libpthread.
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
module("http", {files = "src/http/*.cpp", deps = {"net"},
                packages = when(has_config("http_regex"), "re2"),
                defines = join(when(has_config("http_regex"), "PACE_HAS_HTTP_REGEX"),
                               when(not has_config("http_request_cache"), "PACE_NO_HTTP_REQUEST_CACHE"))})
if tls_enabled or p2p then
    local aws = get_config("crypto") == "aws-lc"
    local provider = aws and "aws-lc" or get_config("crypto") == "openssl4" and "openssl4" or "openssl3"
    module("crypto", {files = "src/crypto/*.cpp", feature = "CRYPTO",
                      frameworks = when(is_plat("macosx", "iphoneos"), "Security", "CoreFoundation"),
                      syslinks = when(is_plat("windows", "mingw"), "crypt32")})
    target("pace_crypto")
        add_files(path.join(pace_root, "src/crypto/vendor/blake3/*.c"), {
            defines = {"BLAKE3_NO_SSE2", "BLAKE3_NO_SSE41", "BLAKE3_NO_AVX2", "BLAKE3_NO_AVX512", "BLAKE3_USE_NEON=0"}
        })
        add_files(path.join(pace_root, "src/crypto/vendor/bearssl/modpow.c"))
        if aws then add_files(path.join(pace_root, "src/crypto/vendor/blake2/blake2s-ref.c")) end
        add_installfiles(path.join(pace_root, "src/crypto/vendor/(bearssl/LICENSE.txt)"),
                         path.join(pace_root, "src/crypto/vendor/(blake2/LICENSE-CC0)"),
                         path.join(pace_root, "src/crypto/vendor/(blake3/LICENSE-CC0)"),
                         {prefixdir = "share/licenses/pace"})
        if get_config("mldsa_backend") == "botan" then
            add_packages("pace-botan")
            add_defines("PACE_MLDSA_BOTAN")
        end
        add_packages(provider, {public = true, links = is_plat("windows") and not aws and "libcrypto" or "crypto"})
    target_end()
end
if p2p then
    module("p2p", {files = "src/p2p/*.cpp", deps = {"net", "crypto"}, feature = "P2P"})
end
if has_config("webrtc") then
    module("webrtc", {files = "src/webrtc/*.cpp", deps = {"p2p", "dns"}, feature = "WEBRTC"})
end
if tls_enabled then
    module("tls", {files = "src/tls/*.cpp", deps = {"net", "crypto"}, feature = "TLS"})
    -- Certificate compression codecs in the server's order of preference, as RFC 8879 algorithm IDs.
    local codec_ids = {zlib = 1, brotli = 2, zstd = 3}
    local compression = get_config("certificate_compression")
    if compression and compression ~= "none" then
        local ids = {}
        target("pace_tls")
            for _, codec in ipairs(compression:split(",", {plain = true})) do
                add_defines("PACE_TLS_" .. codec:upper())
                add_packages(codec, {public = true})
                table.insert(ids, tostring(codec_ids[codec]))
            end
            add_defines("PACE_TLS_CERTIFICATE_CODECS=" .. table.concat(ids, ","))
        target_end()
    end
end
local proxy = has_config("proxy") or has_config("socks5_gssapi")
local dns_enabled = has_config("dns") or proxy or has_config("webrtc")
if dns_enabled then
    module("dns", {files = "src/dns/*.cpp", deps = {"net"}, feature = "DNS",
                   frameworks = when(is_plat("macosx"), "SystemConfiguration", "CoreFoundation"),
                   syslinks = join(when(is_plat("windows", "mingw"), "iphlpapi", "advapi32"),
                                   when(is_plat("macosx", "iphoneos"), "resolv"))})
end
if quic then
    module("quic", {
        files = {"src/quic/native_engine.cpp", "src/quic/core/*.cpp", "src/quic/transport/*.cpp", "src/quic/native/*.cpp"},
        deps = {"net", "tls"},
        feature = "QUIC",
    })
end
local outbound = when(proxy, "proxy")
local tls = when(tls_enabled, "tls")
local dns = when(dns_enabled, "dns")
if has_config("http2") then
    module("http2", {
        files = join({"src/http2/http2.cpp", "src/http2/native.cpp", "src/http2/hpack.cpp"},
                     when(not proxy, "src/http2/url.cpp")),
        deps = join({"net", "http"}, tls, dns),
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
                     frameworks = when(gss and is_plat("macosx", "iphoneos"), "GSS"),
                     syslinks = join(when(gss and is_plat("linux"), "gssapi_krb5"),
                                     when(gss and is_plat("bsd"), "gssapi"),
                                     when(gss and is_plat("windows", "mingw"), "secur32"))})
end
if has_config("http1") then
    -- The gateway services stay in this target until P7: http1::app's mount()/proxy() call them and
    -- the reverse proxy uses the HTTP/1 client, so a separate pace_gateway target would be circular.
    module("http1", {
        files = {"src/http1/*.cpp", "src/gateway/*.cpp"},
        headers = {"gateway"},
        deps = join({"net", "http"}, outbound, tls, dns,
                    when(has_config("http2"), "http2"), when(has_config("http3"), "http3")),
        feature = "HTTP1",
    })
end
if has_config("http3") then
    module("http3", {
        files = join({"src/http3/http3.cpp", "src/http3/native.cpp", "src/http3/qpack.cpp"},
                     when(not proxy, "src/http3/url.cpp")),
        deps = join({"net", "http", "quic"}, dns),
        feature = "HTTP3",
    })
end
if has_config("http_client") and (has_config("http1") or has_config("http2") or has_config("http3")) then
    module("http_client", {files = "src/http_client/*.cpp",
        deps = join({"http", "net"}, when(has_config("http1"), "http1"), when(has_config("http2"), "http2"),
                    when(has_config("http3"), "http3"), dns, tls, outbound), feature = "HTTP_CLIENT"})
end
if has_config("dns") and tls_enabled then
    local doh_h2 = has_config("http2") and tls_enabled
    local doh_h3 = has_config("http3")
    local doq = has_config("quic") or doh_h3
    module("dns_encrypted", {
        files = join({"src/dns_encrypted/dot.cpp"},
                     when(doh_h2 or doh_h3, "src/dns_encrypted/doh.cpp"), when(doq, "src/dns_encrypted/doq.cpp")),
        deps = join({"dns", "tls"}, when(doh_h2, "http2"), when(doh_h3, "http3"), when(doq, "quic")),
        defines = join(when(doh_h2 or doh_h3, "PACE_HAS_DOH"), when(doq, "PACE_HAS_DOQ")),
        private_defines = when(doh_h2, "PACE_DOH_HTTP2"),
        feature = "DNS_ENCRYPTED",
    })
end
if has_config("websocket") then
    module("websocket", {files = "src/websocket/*.cpp", deps = join({"net", "http"}, outbound, tls, when(has_config("http2"), "http2"), when(has_config("http3"), "http3")), feature = "WEBSOCKET"})
end

if has_config("webtransport") and has_config("http3") then
    module("webtransport", {files = "src/webtransport/*.cpp",
                            deps = join({"net", "http", "quic", "http3"}, outbound, tls, dns), feature = "WEBTRANSPORT"})
end

-- Every enabled module: add_deps("pace").
target("pace")
    set_kind("headeronly")
    for _, name in ipairs(modules) do add_deps(name, {public = true}) end
    -- The aggregate header includes every enabled module, so it belongs to the target that links them all.
    add_headerfiles(path.join(pace_root, "include/(pace/pace.hpp)"))
target_end()
