local native_quic = (has_config("quic") or has_config("http3")) and get_config("quic_backend") == "native"
local native_tls = has_config("native_tls") or native_quic
-- Third-party packages, pinned. The runtime and net modules need none of them.
-- xmake's Darwin OpenSSL recipe supplies CFLAGS, replacing Configure's default -O3.
-- Keep the same package configuration for the direct dependency and ngtcp2.
local openssl_configs = is_plat("macosx") and {cflags = "-O3"} or {}
local enable_quic = has_config("quic") or has_config("http3")
if native_tls and get_config("certificate_compression") == "zlib" then add_requires("zlib v1.3.2") end
if native_tls and get_config("certificate_compression") == "brotli" then add_requires("brotli v1.2.1") end
if has_config("uring") and is_plat("linux") then add_requires("liburing 2.12") end
if has_config("tls") or native_tls or enable_quic then
    if get_config("crypto") == "aws-lc" then
        add_requires("aws-lc v5.12.0", {system = false})
    elseif is_plat("windows") and is_arch("arm64") then
        includes(path.join(os.scriptdir(), "../packages/p/pace-openssl3-arm64/xmake.lua"))
        add_requires("pace-openssl3-arm64 3.5.7", {alias = "openssl3", system = false})
    else
        add_requires("openssl3 3.5.7", {configs = openssl_configs})
    end
end
if enable_quic and not native_quic and (get_config("quic_backend") == "ngtcp2" or native_tls) then
    if is_plat("bsd") then
        includes(path.join(os.scriptdir(), "../packages/p/pace-ngtcp2-bsd/xmake.lua"))
        add_requires("pace-ngtcp2-bsd 1.26.0", {alias = "ngtcp2", system = false, configs = {openssl = "openssl3"}})
        add_requireconfs("pace-ngtcp2-bsd.openssl3", {version = "3.5.7", override = true})
    else
        add_requires("ngtcp2 1.26.0", {configs = {openssl = "openssl3"}})
        add_requireconfs("ngtcp2.openssl3", {version = "3.5.7", configs = openssl_configs, override = true})
    end
end
if has_config("http2") and get_config("http2_backend") == "nghttp2" then add_requires("nghttp2 1.70.0") end
if has_config("http3") and get_config("http3_backend") == "nghttp3" then add_requires("nghttp3 v1.18.0") end
