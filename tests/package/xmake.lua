-- An application that installs PACE through the repo-xmake recipe, as the install guide describes.
-- PACE_PACKAGE_REPO points at a local repo-xmake checkout (default: the published repository);
-- PACE_PACKAGE_SOURCEDIR builds the checked-out commit; PACE_PACKAGE_CONFIGS selects modules, for
-- example "tls=true,dns=true,quic=true".
set_project("pace_package_consumer")
add_rules("mode.release")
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
-- Build the consumer with the standard the package was built with.
set_languages(configs.cxxstandard or "cxx20")
local version = os.getenv("PACE_PACKAGE_VERSION")
add_requires(version and ("pace " .. version) or "pace", {configs = configs})

target("consumer")
    set_kind("binary")
    add_files("main.cpp")
    add_packages("pace")
    if version and (version:match("^1%.0%.0%-alpha") or version == "1.0.0-beta.1")
        and not os.getenv("PACE_PACKAGE_SOURCEDIR") then
        add_defines("PACE_PACKAGE_LEGACY_TLS")
    end
    if is_plat("windows") then add_cxxflags("/utf-8") end

if configs.modules then
    target("module_consumer")
        set_kind("binary")
        add_files("module_main.cpp")
        add_packages("pace")
        set_policy("build.c++.modules", true)
end
