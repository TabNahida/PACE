local quic = has_config("quic") or has_config("http3")
local tls_enabled = has_config("tls") or quic
-- Third-party packages, pinned. The runtime and net modules need none of them.
-- xmake's Darwin OpenSSL recipe supplies CFLAGS, replacing Configure's default -O3.
local openssl_configs = is_plat("macosx") and {cflags = "-O3"} or {}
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
    elseif is_plat("windows") and is_arch("arm64") then
        add_requires("pace-openssl3-arm64 3.5.7", {alias = "openssl3", system = false})
    else
        add_requires("openssl3 3.5.7", {configs = openssl_configs})
    end
end

-- OpenSSL for Windows ARM64 with MSVC's default stack-probe threshold instead of /Gs0, which miscompiles
-- function prologues on that target (docs/contributing/windows-arm64-openssl.md). It keeps the upstream source,
-- checksums and installer under a separate identity, so a cached /Gs0 binary cannot be reused. The same change is
-- proposed for xmake-repo's openssl3 recipe (xmake-io/xmake-repo#11401); switch back to openssl3 once it is merged.
package("pace-openssl3-arm64")
    set_base("openssl3")
    set_policy("package.precompiled", false)
    on_install("windows", function (package)
        assert(package:is_arch("arm64"), "the OpenSSL stack-probe correction is only for Windows ARM64")
        local config = "Configurations/10-main.conf"
        local content = io.readfile(config)
        local corrected, count = content:gsub("/Gs0 /GF /Gy", "/Gs4096 /GF /Gy")
        assert(count == 1, "OpenSSL compiler flags changed; review the ARM64 stack-probe correction")
        io.writefile(config, corrected)
        package:base():script("install")(package)
    end)
package_end()
