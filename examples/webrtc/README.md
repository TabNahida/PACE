# Local WebRTC DataChannel check

[中文](README.zh.md)

Run a browser and PACE on the **same machine**. They exchange an offer and answer for one data section over a loopback WebSocket. Each peer opens a reliable, ordered channel over SCTP and authenticated DTLS 1.2. The WebSocket closes before the data checks. Each channel carries UTF-8 text, empty text, empty binary and a 64 KiB binary message in both directions.

PACE then closes its channel, reuses the stream ID and requests a file from the browser. Optionally select a local file up to 65536 bytes before starting, or let the page generate a 49153-byte sample. PACE processes the bytes in memory and returns the length and SHA-256 digest over the new channel. The browser compares both values and confirms the result.

## Run

From the repository root, build the example and serve only this example's directory.

```sh
xmake f -c -m release --webrtc=y --websocket=y --examples=y --http1=n --tls=n -y
xmake build webrtc_signaling
python3 -m http.server 8000 --bind 127.0.0.1 --directory examples/webrtc
```

In another terminal, substitute your machine's active IPv4 address for the example address. Browsers often omit loopback candidates.

```sh
xmake run webrtc_signaling 192.168.1.20 8000
```

Open the single-use URL printed by PACE. Choose **Browser offers** or **PACE offers**. Restart the C++ program and open its new URL for another attempt. Use the same page port in both commands. The example requires the exact page origin, WebSocket Host and random path. Do not share the URL. PACE generates a fresh P-256 key and self-signed certificate for every run. The peers exchange SHA-256 fingerprints over signaling. For remote deployments, use confidential, authenticated signaling.

## Interpret the result

- `host/host mdns=1/1` means one privacy hostname was resolved. The signaling server only dials a host candidate matching the chosen local interface. A browser may also provide a numeric host directly.
- `host/prflx` means an authenticated inbound ICE request revealed the peer address. This can work even when multicast is unavailable.
- `DTLS verified role=active` means the browser offered and PACE initiated DTLS. When PACE offers, the browser initiates DTLS and PACE reports `role=passive`.
- `DCEP opened` means each peer has opened a channel. The DTLS client uses even IDs and the server uses odd IDs.
- `Bidirectional DataChannel passed` in the page and `DataChannel passed reopened=...` in PACE confirm both transfers and the file check on the reopened stream. The driver also calculates the digest independently.

The [browser driver](../../tests/interop/webrtc_browser.py) serves this page on a random loopback port and checks both offer directions. It requires Python 3.10+ and Playwright. Install the browser dependencies in a test environment.

```sh
python3 -m pip install playwright==1.66.1
python3 -m playwright install --with-deps --only-shell chromium firefox
python3 tests/interop/webrtc_browser.py build/linux/x86_64/release/webrtc_signaling --address 192.168.1.20 --require-mdns
```

Adjust the binary path to match the build. The optional `--require-mdns` flag requires at least one successful multicast lookup across the runs. No public signaling, STUN or TURN service is needed.

## Linux network tests

Use a disposable Linux VM with Python 3.12+, Playwright browsers, iproute2, nftables, setpriv and coturn. The NAT driver requires sudo for namespaces and traffic shaping. It drops privileges before starting the browsers, PACE and coturn. Run it with the same Python interpreter used to install Playwright.

```sh
peer=build/linux/arm64/release/webrtc_signaling
PACE_WEBRTC_RESTART=1 python3 tests/interop/webrtc_browser.py "$peer" --address 192.168.5.15 --require-mdns
sudo env PACE_IO_BACKEND=epoll "$(command -v python3)" tests/interop/webrtc_nat.py "$peer"
sudo env PACE_IO_BACKEND=io_uring "$(command -v python3)" tests/interop/webrtc_nat.py "$peer" --relay --weak
```

Adjust the local interface and binary path. The local restart check keeps both DataChannels open through a browser ICE restart. The NAT driver uses separate UDP network namespaces behind two routers. Only signaling and the test page use shared loopback. The driver supplies isolated STUN, passes pre-bound UDP sockets to PACE and allows only the lab peer's public address. Chromium disables host obfuscation for this isolated test. The regular local test still exercises mDNS.

`--relay` blocks direct UDP between routers and requires PACE to allocate, renew and release a TURN relay. `--weak` adds 25 ms delay with 5 ms jitter, 1% loss and 5% reordering on each WAN egress. During channel reuse the browser confirms closure on the surviving stream before PACE reopens the ID.

Use `--restart` in place of `--relay` to interrupt the old direct mapping when PACE starts its new TURN allocation. Browser offers must migrate the existing channels to the relay. PACE offers serve as direct controls. Add `--keep-direct` to reproduce the known Chromium timeout when the higher-priority direct path remains usable.
