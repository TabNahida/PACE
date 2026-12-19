option("paced", {default = false, showmenu = true, description = "Build the configuration-driven HTTP gateway"})

if has_config("paced") then
    if not has_config("http1") then raise("paced requires --http1=y") end
    add_requires("toml++ v3.4.0")
    local pace_root = path.directory(os.scriptdir())
    target("paced")
        set_kind("binary")
        add_files(path.join(pace_root, "apps/paced/*.cpp"))
        add_packages("toml++")
        if get_config("mldsa_backend") == "botan" then add_defines("PACED_MLDSA_BOTAN") end
        add_deps("pace_http1")
    target_end()
end
