option("examples", {default = true, showmenu = true, description = "Build runnable examples and tutorials"})

-- Paths stay anchored to PACE when included by another project.
local pace_root = path.directory(os.scriptdir())
if has_config("examples") then
    local servers = {"echo_server"}
    if has_config("http1") then table.insert(servers, "http_server") end
    if has_config("http1") and (has_config("tls") or has_config("quic") or has_config("http3")) then
        table.insert(servers, "multi_site_server")
    end
    for _, name in ipairs(servers) do
        target(name)
            set_kind("binary")
            add_files(path.join(pace_root, "examples", name .. ".cpp"))
            add_deps("pace")
        target_end()
    end
    if has_config("webrtc") and has_config("websocket") then
        target("webrtc_signaling")
            set_kind("binary")
            add_files(path.join(pace_root, "examples/webrtc/signaling.cpp"))
            add_deps("pace_webrtc", "pace_websocket")
            set_rundir(pace_root)
        target_end()
    end
    local tutorials = {"tutorial_tasks", "tutorial_structured", "tutorial_tcp", "tutorial_udp", "tutorial_workers", "tutorial_shutdown"}
    if has_config("http1") and has_config("http_client") then
        table.insert(tutorials, "tutorial_http")
        table.insert(tutorials, "tutorial_http_client")
    end
    if has_config("websocket") then table.insert(tutorials, "tutorial_websocket") end
    if has_config("tls") then table.insert(tutorials, "tutorial_tls") end
    if has_config("http2") then table.insert(tutorials, "tutorial_http2") end
    if has_config("dns") then table.insert(tutorials, "tutorial_dns") end
    if has_config("quic") or has_config("http3") then table.insert(tutorials, "tutorial_quic") end
    if has_config("http3") then table.insert(tutorials, "tutorial_http3") end
    for _, name in ipairs(tutorials) do
        target(name)
            set_kind("binary")
            add_files(path.join(pace_root, "examples", name .. ".cpp"))
            add_deps("pace")
            set_rundir(pace_root)
            if has_config("tests") then add_tests("default") end
        target_end()
    end
    -- The complete programs of the README and the tutorial chapters, exactly as the pages show them
    -- (scripts/check_snippets.py). They use fixed loopback ports and some never exit, so scripts/run_tutorials.py
    -- runs them, not xmake test.
    local chapters = {
        {"04_tasks"}, {"05_tcp_client"}, {"05_tcp_server"}, {"06_udp_client"}, {"06_udp_server"}, {"08_workers"},
        {"09_shutdown"}, {"18_profiles"},
        {"00_readme_server", "http1"}, {"00_readme_client", "http1", "http_client"}, {"01_hello", "http1"},
        {"02_client", "http1", "http_client"}, {"03_server", "http1", "http_client"}, {"14_gateway", "http1"},
        {"14_api", "http1"}, {"19_gateway", "http1"},
        {"10_resolve", "dns"},
        {"11_ws_server", "websocket"}, {"11_ws_client", "websocket"},
        {"12_h2_server", "http2"}, {"12_h2_client", "http2"},
        {"13_h3_get", "http3"}, {"13_h3_server", "http3"}, {"13_h3_client", "http3"},
        {"15_socks5_server", "proxy"}, {"15_socks5_client", "proxy", "http1", "http_client"},
        {"16_edge", "proxy", "http1"},
        {"17_wt_server", "http3", "webtransport"}, {"17_wt_client", "http3", "webtransport"},
    }
    for _, chapter in ipairs(chapters) do
        local enabled = true
        for index = 2, #chapter do
            enabled = enabled and has_config(chapter[index])
        end
        if enabled then
            target("chapter" .. chapter[1])
                set_kind("binary")
                add_files(path.join(pace_root, "examples", "tutorials", chapter[1] .. ".cpp"))
                add_deps("pace")
                set_rundir(pace_root)
            target_end()
        end
    end
end
