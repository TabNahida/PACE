# Guides

[简体中文](README.zh.md) · [Documentation](../README.md)

Recipes for specific tasks. Each guide stands on its own and assumes you know the basics from the
[tutorial](../tutorial/README.md); exact signatures and defaults are in the [reference](../reference/README.md).

| Guide | When you need to |
|:--|:--|
| [Run a multi-protocol server](multi-protocol-server.md) | Serve several sites over HTTP/1.1, HTTP/2 and HTTP/3 with TLS certificates per site, redirect http to https, run workers, stop gracefully and reload certificates |
| [HTTP configuration and recipes](http-recipes.md) | Control response completion and closing, keep an explicit listener, add HTTPS, reuse connections, set bounds, check headers before accepting a body |
| [Protocol tuning](protocol-tuning.md) | Reuse buffers, set deadlines and concurrency limits for TCP, UDP, DNS, TLS, WebSocket, HTTP/1, HTTP/2, HTTP/3 and QUIC, and place work on workers |
| [CONNECT-UDP](connect-udp.md) | Relay UDP, DNS or QUIC through an HTTP proxy |
| [TUN devices](tun-devices.md) | Read and write IP packets from a TUN device on Linux (multi-queue too), Android, macOS, FreeBSD, or Wintun on Windows |
| [Opening an authenticated CBC packet](crypto-packets.md) | Verify an ESP-style HMAC before CBC decryption |

More guides arrive with the 1.0 protocol work: reverse proxying, SNI routing, custom congestion control, relays
and tunnels, SOCKS5 and ECH.
