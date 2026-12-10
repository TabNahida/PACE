local quic = has_config("quic") or has_config("http3")
local tls_enabled = has_config("tls") or quic
-- Third-party packages, pinned. The runtime and net modules need none of them.
-- Certificate compression codecs, a comma-separated list checked by the option (xmake/options.lua).
local codec_versions = {zlib = "zlib v1.3.2", brotli = "brotli v1.2.1", zstd = "zstd v1.5.7"}
local compression = get_config("certificate_compression")
if tls_enabled and compression and compression ~= "none" then
    for _, codec in ipairs(compression:split(",", {plain = true})) do
        if codec_versions[codec] then add_requires(codec_versions[codec]) end
    end
end
if has_config("uring") and is_plat("linux") then add_requires("liburing 2.12") end
if tls_enabled then
    if get_config("crypto") == "aws-lc" then
        add_requires("aws-lc v5.12.0", {system = false})
    elseif get_config("crypto") == "openssl4" then
        -- The openssl4 recipe lacks the Windows ARM64 stack-probe correction of openssl3 (see below).
        if is_plat("windows") and is_arch("arm64") then
            raise("crypto=openssl4 is not supported on Windows ARM64; use openssl or aws-lc")
        end
        add_requires("openssl4 4.0.3")
    else
        -- xmake-repo's openssl3 builds Windows ARM64 with /Gs4096 instead of /Gs0, which miscompiled function
        -- prologues there (docs/contributing/windows-arm64-openssl.md, xmake-io/xmake-repo#11401), and keeps
        -- OpenSSL's -O3 outside MSVC (xmake-io/xmake-repo#11456).
        add_requires("openssl3 3.5.7")
    end
end
