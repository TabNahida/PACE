-- An application that installs PACE through the repo-xmake recipe, as the install guide describes.
-- PACE_PACKAGE_REPO points at a local repo-xmake checkout (default: the published repository);
-- PACE_PACKAGE_SOURCEDIR builds the checked-out commit; PACE_PACKAGE_CONFIGS selects modules, for
-- example "tls=true,dns=true,quic=true".
set_project("pace_package_consumer")
add_rules("mode.debug", "mode.release")
add_repositories("tab-repo " .. (os.getenv("PACE_PACKAGE_REPO") or "https://github.com/TabNahida/repo-xmake.git"))

local configs = {}
for item in (os.getenv("PACE_PACKAGE_CONFIGS") or ""):gmatch("[^,]+") do
    local name, value = item:match("^%s*([%w_]+)%s*=%s*(.-)%s*$")
    if value == "true" or value == "false" then
        configs[name] = value == "true"
    else
        configs[name] = value
    end
end
-- The main consumer uses the package's language mode.
set_languages(configs.cxxstandard or "cxx20")
if configs.runtimes then set_runtimes(configs.runtimes) end
local version = os.getenv("PACE_PACKAGE_VERSION")
add_requires(version and ("pace " .. version) or "pace", {configs = configs})

target("consumer")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
    if is_plat("windows") and configs.runtimes == "MD" and configs.cxxstandard == "cxx23" then
        add_defines("PACE_TEST_MSVC_PROXY")
    end
    -- The checked-out commit and the releases from 1.0.0-rc.1 on have the frozen 1.0 API.
    local frozen = version and (version:match("^[1-9]%d*%.%d+%.%d+%-rc%.%d+$") or version:match("^[1-9]%d*%.%d+%.%d+$"))
    if os.getenv("PACE_PACKAGE_SOURCEDIR") or frozen then add_defines("PACE_PACKAGE_CURRENT") end
    if os.getenv("PACE_PACKAGE_SOURCEDIR") then
        add_defines('PACE_EXPECTED_PROFILE="' .. (configs.resource_profile or "throughput") .. '"')
    end
    if os.getenv("PACE_PACKAGE_SOURCEDIR") and (configs.tls or configs.quic or configs.http3) then
        before_build(function (target)
            local licences = path.join(target:pkg("pace"):installdir(), "share/licenses/pace")
            for _, notice in ipairs({"bearssl/LICENSE.txt", "blake2/LICENSE-CC0", "blake3/LICENSE-CC0"}) do
                assert(os.isfile(path.join(licences, notice)), "PACE package is missing " .. notice)
            end
        end)
    end
    if version and (version:match("^1%.0%.0%-alpha") or version == "1.0.0-beta.1")
        and not os.getenv("PACE_PACKAGE_SOURCEDIR") then
        add_defines("PACE_PACKAGE_LEGACY_TLS")
    end
    if is_plat("windows") then add_cxxflags("/utf-8") end

-- Compile the same header consumer as C++23 against the default C++20 package.
if os.getenv("PACE_TEST_CXX23_CONSUMER") == "1" then
    target("consumer_cxx23")
        set_kind("binary")
        set_languages("cxx23")
        add_files("main.cpp")
        add_defines("PACE_PACKAGE_CURRENT", "PACE_TEST_CXX23")
        add_packages("pace")
end

if configs.modules then
    target("module_consumer")
        set_kind("binary")
        add_files("module_main.cpp")
        add_packages("pace")
        set_policy("build.c++.modules", true)
end
