# Local WebRTC ICE check

[中文](README.zh.md)

Use a browser and a PACE process on the **same machine**. The page exchanges a single data-section offer and answer over a loopback WebSocket. The test succeeds when the browser reports connected or completed, PACE nominates a pair and receives a DTLS ClientHello. The example then closes. No encrypted channel or SCTP data transfer is available yet.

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

Open the single-use URL printed by PACE. Choose **Browser offers** or **PACE offers**. Restart the C++ program and open its new URL for another attempt. Use the same page port in both commands. The example requires the exact page origin, WebSocket Host and random path. Do not share the URL. The SDP fingerprint belongs to the public test fixture in `tests/certs/localhost.pem`. The example never uses its private key.

## Interpret the result

- `host/host mdns=1/1` means one privacy hostname was resolved. The signaling server only dials a host candidate matching the chosen local interface. A browser may also provide a numeric host directly.
- `host/prflx` means an authenticated inbound ICE request revealed the peer address. This can work even when multicast is unavailable.
- A ClientHello count confirms the first inbound DTLS flight. The browser initiates DTLS in both offer directions. PACE does not send a ServerHello or authenticate the browser certificate yet.

The [browser driver](../../tests/interop/webrtc_browser.py) serves this page on a random loopback port and checks both offer directions. It requires Python 3.10+ and Playwright. Install the browser dependencies in a test environment.

```sh
python3 -m pip install playwright==1.66.1
python3 -m playwright install --with-deps --only-shell chromium firefox
python3 tests/interop/webrtc_browser.py build/linux/x86_64/release/webrtc_signaling --address 192.168.1.20 --require-mdns
```

Adjust the binary path to match the build. The optional `--require-mdns` flag requires at least one successful multicast lookup across the runs. No public signaling, STUN or TURN service is needed.
