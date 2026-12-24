-- Copied into a clean directory with only the paced sources by check_paced_standalone.sh.
set_project("paced_consumer")
set_languages("cxx20")
add_rules("mode.release")
add_repositories("tab-repo " .. os.getenv("PACE_PACKAGE_REPO"))

local full = os.getenv("PACE_PACED_PROFILE") == "full"
add_requires("pace", {configs = {
    http1 = true, tls = full, http2 = full, http3 = full, dns = full,
    uring = full and is_plat("linux")
}})
add_requires("toml++ v3.4.0")

target("paced")
    set_kind("binary")
    add_files("main.cpp", "observe.cpp")
    add_packages("pace", "toml++")
