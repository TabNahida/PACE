local quic = has_config("quic") or has_config("http3")
local native_tls = has_config("native_tls") or quic
-- Third-party packages, pinned. The runtime and net modules need none of them.
-- xmake's Darwin OpenSSL recipe supplies CFLAGS, replacing Configure's default -O3.
local openssl_configs = is_plat("macosx") and {cflags = "-O3"} or {}
if native_tls and get_config("certificate_compression") == "zlib" then add_requires("zlib v1.3.2") end
if native_tls and get_config("certificate_compression") == "brotli" then add_requires("brotli v1.2.1") end
if has_config("uring") and is_plat("linux") then add_requires("liburing 2.12") end
if has_config("tls") or native_tls then
    if get_config("crypto") == "aws-lc" then
        add_requires("aws-lc v5.12.0", {system = false})
    elseif is_plat("windows") and is_arch("arm64") then
        includes(path.join(os.scriptdir(), "../packages/p/pace-openssl3-arm64/xmake.lua"))
        add_requires("pace-openssl3-arm64 3.5.7", {alias = "openssl3", system = false})
    else
        add_requires("openssl3 3.5.7", {configs = openssl_configs})
    end
end
