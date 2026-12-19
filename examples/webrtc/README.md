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
