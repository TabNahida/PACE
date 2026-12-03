-- Published tags through beta.1 retain their original engine options.
-- The checkout override always uses the current source and link layout.
local function legacy_version(package)
    return not os.getenv("PACE_PACKAGE_SOURCEDIR") and package:version() and package:version():le("1.0.0-beta.1")
end

local function provider_name(package)
    if package:config("crypto") == "aws-lc" then
        return "aws-lc"
    elseif package:is_plat("windows") and package:is_arch("arm64") then
        return "pace-openssl3-arm64"
    end
    return "openssl3"
end

-- PACE 1.0 recipe. This repository doubles as an xmake package repository:
--   add_repositories("pace https://github.com/TabNahida/PACE.git main")
--   add_requires("pace", {configs = {http2 = true}})
-- Each module is a config, like Boost's. The libraries keep their pace_ prefix (libpace_http1.a).
-- The recipe moves to xmake-repo once the 1.0 API is frozen; xmake-repo keeps the 0.x versions.
package("pace")
    set_homepage("https://github.com/TabNahida/PACE")
    set_description("Parallel Async Coroutine Engine: C++20 coroutine networking from sockets to HTTP/3.")
    set_license("MIT")

    add_urls("https://github.com/TabNahida/PACE/archive/refs/tags/v$(version).tar.gz",
             "https://github.com/TabNahida/PACE.git")
    add_versions("1.0.0-alpha.5", "c64b6e8d036fb0a50a8af2c5a440dc99aeb684efd71ffa76549877902b24ea9a")
    add_versions("1.0.0-alpha.6", "8b7df6f6d5ff07db02fbcaf34b6c043f96b1a1777461b073e5454d5c17d5f1a0")
    add_versions("1.0.0-beta.1", "48f7cb13a414ae87ba89caf7368dd37e280a7316fc15e455efdeef7ba0e1d764")

    -- CI installs the checked-out commit instead of a published version.
    if os.getenv("PACE_PACKAGE_SOURCEDIR") then
        set_sourcedir(os.getenv("PACE_PACKAGE_SOURCEDIR"))
    end

    add_configs("shared", {description = "Build shared libraries.", default = false, type = "boolean", readonly = true})
    add_configs("http_client", {description = "Unified client for the enabled HTTP protocols.", default = true, type = "boolean"})
    add_configs("http1", {description = "HTTP/1.0 and HTTP/1.1, including the gateway services.", default = true, type = "boolean"})
    add_configs("websocket", {description = "WebSocket.", default = true, type = "boolean"})
    add_configs("tls", {description = "TLS streams over the selected crypto provider.", default = false, type = "boolean"})
    add_configs("native_tls", {description = "Historical TLS option (through beta.1). Use tls with current PACE.", default = ""})
    add_configs("dns", {description = "Native asynchronous DNS resolver.", default = false, type = "boolean"})
    add_configs("proxy", {description = "SOCKS5 and outbound proxy chains.", default = false, type = "boolean"})
    add_configs("socks5_gssapi", {description = "SOCKS5 GSS-API.", default = false, type = "boolean"})
    add_configs("quic", {description = "QUIC (http3 enables it too).", default = false, type = "boolean"})
    add_configs("quic_backend", {description = "QUIC transport; native also runs on Windows.", default = "", values = {"", "ngtcp2", "openssl", "native"}})
    add_configs("http2", {description = "HTTP/2.", default = false, type = "boolean"})
    add_configs("http2_backend", {description = "HTTP/2 engine.", default = "", values = {"", "native", "nghttp2"}})
    add_configs("http3", {description = "HTTP/3.", default = false, type = "boolean"})
    add_configs("http3_backend", {description = "HTTP/3 engine.", default = "", values = {"", "native", "nghttp3"}})
    add_configs("crypto", {description = "Cryptographic provider.", default = "openssl", values = {"openssl", "aws-lc"}})
    add_configs("certificate_compression", {description = "Native TLS 1.3 certificate compression codec.", default = "none", values = {"none", "zlib", "brotli"}})
    add_configs("uring", {description = "Linux io_uring readiness backend.", default = false, type = "boolean"})
    add_configs("modules", {description = "The C++20 named module (import pace).", default = false, type = "boolean"})
    add_configs("profiling", {description = "Intrusive per-thread stage timings.", default = false, type = "boolean"})

    on_load(function (package)
        local quic = package:config("quic") or package:config("http3")
        local legacy = legacy_version(package)
        local alpha5 = legacy and package:version():le("1.0.0-alpha.5")
        local alpha6 = legacy and package:version():le("1.0.0-alpha.6")
        local quic_backend = package:config("quic_backend")
        if not legacy then
            assert(package:config("native_tls") == "",
                   "package(pace): native_tls was removed; enable tls and omit native_tls")
            for _, protocol in ipairs({"quic", "http2", "http3"}) do
                assert(package:config(protocol .. "_backend") == "",
                       "package(pace): " .. protocol .. "_backend was removed; enable " .. protocol .. " instead")
            end
        end
        if quic_backend == "" then quic_backend = "ngtcp2" end
        local native_quic = quic and (not legacy or quic_backend == "native")
        local native_tls = legacy and (package:config("native_tls") == true or native_quic)
        local tls = package:config("tls") or (not legacy and quic)
        local crypto = tls or native_tls
        if quic and not native_quic then
            if package:is_plat("windows", "mingw") then
                raise("package(pace): ngtcp2 and OpenSSL QUIC need a POSIX platform; set quic_backend = \"native\"")
            end
            if package:config("crypto") == "aws-lc" then
                raise("package(pace): ngtcp2 and OpenSSL QUIC need OpenSSL; set quic_backend = \"native\" for AWS-LC")
            end
        end

        if crypto or quic then
            local provider = provider_name(package)
            local settings = {private = not legacy}
            if provider ~= "openssl3" then settings.system = false end
            local version = provider == "aws-lc" and " v5.12.0" or " 3.5.7"
            package:add("deps", provider .. version, settings)
        end
        if quic and not native_quic and (quic_backend == "ngtcp2" or native_tls) then
            if package:is_plat("bsd") then
                package:add("deps", "pace-ngtcp2-bsd 1.26.0", {configs = {openssl = "openssl3"}})
            else
                package:add("deps", "ngtcp2 1.26.0", {configs = {openssl = "openssl3"}})
            end
        end
        if legacy and package:config("http2") and (alpha5 or package:config("http2_backend") == "nghttp2") then
            package:add("deps", "nghttp2 1.70.0")
        end
        if legacy and package:config("http3") and (alpha6 or package:config("http3_backend") == "nghttp3") then
            package:add("deps", "nghttp3 v1.18.0")
        end
        if package:config("uring") then
            assert(package:is_plat("linux"), "package(pace): uring requires Linux")
            package:add("deps", "liburing 2.12")
            package:add("defines", "PACE_HAS_IO_URING")
        end
        local codec = package:config("certificate_compression")
        if (native_tls or (not legacy and tls)) and codec == "zlib" then
            package:add("deps", "zlib v1.3.2")
        elseif (native_tls or (not legacy and tls)) and codec == "brotli" then
            package:add("deps", "brotli v1.2.1")
        end

        -- Dependents before their dependencies, as xmake/targets.lua links them.
        local proxy = not alpha5 and (package:config("proxy") or package:config("socks5_gssapi"))
        local enabled = {
            module = package:config("modules"),
            http_client = not alpha5 and package:config("http_client") and (package:config("http1") or package:config("http2") or package:config("http3")),
            http3 = package:config("http3"),
            http2 = package:config("http2"),
            http1 = package:config("http1"),
            websocket = package:config("websocket"),
            quic = quic,
            dns_encrypted = package:config("dns") and (native_tls or (not legacy and tls)),
            proxy = proxy,
            dns = package:config("dns") or proxy,
            tls = tls,
            tls_native = native_tls,
            crypto = crypto,
        }
        for _, name in ipairs({"module", "http_client", "websocket", "http1", "dns_encrypted", "proxy", "http3", "http2", "quic", "dns", "tls",
                               "tls_native", "crypto"}) do
            if enabled[name] then
                package:add("links", "pace_" .. name)
                if name == "tls_native" then
                    package:add("defines", "PACE_HAS_NATIVE_TLS")
                elseif name ~= "module" then
                    package:add("defines", "PACE_HAS_" .. name:upper())
                end
            end
        end
        if enabled.dns_encrypted and not alpha6 then
            if enabled.http3 or (enabled.http2 and enabled.tls) then
                package:add("defines", "PACE_HAS_DOH")
            end
            if quic then
                package:add("defines", "PACE_HAS_DOQ")
            end
        end
        package:add("links", "pace_http", "pace_net", "pace_runtime")
        if legacy and quic and quic_backend == "ngtcp2" then
            package:add("defines", "PACE_QUIC_NGTCP2")
        elseif legacy and native_quic then
            package:add("defines", "PACE_QUIC_NATIVE")
        end
        if proxy and package:config("socks5_gssapi") then
            package:add("defines", "PACE_HAS_SOCKS5_GSSAPI")
            if package:is_plat("macosx") then package:add("frameworks", "GSS")
            elseif package:is_plat("windows", "mingw") then package:add("syslinks", "secur32")
            elseif package:is_plat("bsd") then package:add("syslinks", "gssapi")
            else package:add("syslinks", "gssapi_krb5") end
        end
        if package:config("profiling") then
            package:add("defines", "PACE_ENABLE_PROFILING")
        end

        if package:is_plat("macosx") then
            if crypto then
                package:add("frameworks", "Security", "CoreFoundation")
            end
            if enabled.dns then
                package:add("frameworks", "SystemConfiguration", "CoreFoundation")
            end
        end
        if package:is_plat("windows", "mingw") then
            if crypto then
                package:add("syslinks", "crypt32")
            end
            if enabled.dns then
                package:add("syslinks", "iphlpapi", "advapi32")
            end
            package:add("syslinks", "ws2_32", "bcrypt")
            package:add("defines", "WIN32_LEAN_AND_MEAN", "NOMINMAX", "_WIN32_WINNT=0x0A00")
        else
            package:add("syslinks", "pthread")
        end
    end)

    -- Export only the crypto portion of the private provider dependency. Keep its own link directories and
    -- platform libraries, and filter full archive paths for consumers using add_packages(..., {linkpath = true}).
    on_fetch(function (package, opt)
        if legacy_version(package) or opt.system then return end
        local info = package:find_package("xmake::pace", opt)
        if not info then return end
        local provider = package:dep(provider_name(package))
        if not provider then return info end
        local crypto = provider:fetch()
        if not crypto then return end
        for _, field in ipairs({"linkdirs", "syslinks", "frameworks"}) do
            info[field] = table.join(info[field], crypto[field])
        end
        for _, field in ipairs({"links", "libfiles"}) do
            for _, item in ipairs(table.wrap(crypto[field])) do
                local name = path.filename(item):lower():gsub("^lib", "")
                if name == "crypto" or name:match("^crypto[.%-_]") then
                    info[field] = table.join(info[field], {item})
                end
            end
        end
        return info
    end)

    on_install("linux", "macosx", "bsd", "windows", "mingw", function (package)
        local configs = {
            cxxstandard = "cxx20",
            tests = false,
            examples = false,
            benchmarks = false,
            components = false,
            scaling = false,
        }
        for _, name in ipairs({"http1", "websocket", "tls", "dns", "quic", "http2", "http3", "crypto",
                               "certificate_compression", "uring", "modules", "profiling"}) do
            configs[name] = package:config(name)
        end
        local legacy = legacy_version(package)
        if not legacy or package:version():gt("1.0.0-alpha.5") then
            configs.http_client = package:config("http_client")
            configs.proxy = package:config("proxy")
            configs.socks5_gssapi = package:config("socks5_gssapi")
        end
        if legacy then
            configs.native_tls = package:config("native_tls") == true
            for _, protocol in ipairs({"quic", "http2", "http3"}) do
                local name = protocol .. "_backend"
                local value = package:config(name)
                if value ~= "" and (protocol == "quic" or
                   (protocol == "http2" and package:version():gt("1.0.0-alpha.5")) or
                   (protocol == "http3" and package:version():gt("1.0.0-alpha.6"))) then
                    configs[name] = value
                end
            end
        end
        import("package.tools.xmake").install(package, configs)
    end)

    on_test(function (package)
        local quic_check = legacy_version(package) and
            "pace::io_context io; pace::quic::context config; pace::quic::connection quic(io, config);" or
            "pace::io_context io; pace::quic::connection quic(io, pace::tls::config{});"
        assert(package:check_cxxsnippets({test = [[
            void test() {
                pace::run([]() -> pace::task<void> { co_await pace::yield(); });
            #ifdef PACE_HAS_HTTP1
                pace::http::app app;
                app.get("/", [] { return pace::http::text("ok"); });
            #endif
            #ifdef PACE_HAS_QUIC
                ]] .. quic_check .. "\n" .. [[
            #endif
            }
        ]]}, {configs = {languages = "c++20"}, includes = "pace/pace.hpp"}))
    end)
