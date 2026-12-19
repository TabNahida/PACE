"""Exercise aiortc SDP and independent aioice STUN framing against pace_webrtc_peer.

Install aiortc==1.17.2 and aioice==0.15.1 in a test venv. Only loopback is used.
"""
import asyncio
import importlib.metadata
import socket
import sys
from aioice import stun
from aiortc import RTCConfiguration, RTCPeerConnection
from aiortc.sdp import SessionDescription


async def exchange(binary, description):
    ice = SessionDescription.parse(description.sdp).media[0].ice
    loop = asyncio.get_running_loop()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        sock.setblocking(False)
        sdp = description.sdp + f"a=candidate:1 1 udp 2130706431 127.0.0.1 {sock.getsockname()[1]} typ host\r\n"
        peer = await asyncio.create_subprocess_exec(binary, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
        try:
            peer.stdin.write(sdp.encode())
            peer.stdin.close()
            lines = []
            while (line := (await peer.stdout.readline()).strip()):
                lines.append(line.decode())
            local = SessionDescription.parse("\r\n".join(lines) + "\r\n").media[0]
            assert local.sctp_port == 5000 and local.ice_candidates_complete
            assert local.dtls.role == ("client" if description.type == "offer" else "auto")
            ufrag, password = local.ice.usernameFragment, local.ice.password
            host, = local.ice_candidates
            address = (host.ip, host.port)
            assert host.ip == "127.0.0.1"
            data, sender = await loop.sock_recvfrom(sock, 2048)
            probe = stun.parse_message(data)
            assert sender == address and probe.check_message_integrity(ice.password.encode())
            assert probe.attributes["USERNAME"] == f"{ice.usernameFragment}:{ufrag}"
            controlling = description.type == "offer"
            assert ("ICE-CONTROLLED" if controlling else "ICE-CONTROLLING") in probe.attributes
            reply = stun.Message(stun.Method.BINDING, stun.Class.RESPONSE, transaction_id=probe.transaction_id)
            reply.attributes["XOR-MAPPED-ADDRESS"] = sender
            reply.add_message_integrity(ice.password.encode())
            await loop.sock_sendto(sock, bytes(reply), address)

            request = stun.Message(stun.Method.BINDING, stun.Class.REQUEST)
            request.attributes["USERNAME"] = f"{ufrag}:{ice.usernameFragment}"
            request.attributes["PRIORITY"] = 1862270975
            request.attributes["ICE-CONTROLLING" if controlling else "ICE-CONTROLLED"] = 123
            request.add_message_integrity(password.encode())
            await loop.sock_sendto(sock, bytes(request), address)
            data, sender = await loop.sock_recvfrom(sock, 2048)
            response = stun.parse_message(data)
            assert sender == address and response.check_message_integrity(password.encode())
            assert response.transaction_id == request.transaction_id and response.message_class == stun.Class.RESPONSE
            assert response.attributes["XOR-MAPPED-ADDRESS"] == sock.getsockname()
            assert await peer.wait() == 0
            print(description.type, "UDP host/host", "authenticated")
        finally:
            if peer.returncode is None:
                peer.kill()
                await peer.wait()


async def main(binary):
    for name in ("aiortc", "aioice"):
        print(name, importlib.metadata.version(name))
    a, b = (RTCPeerConnection(RTCConfiguration(iceServers=[])) for _ in range(2))
    try:
        a.createDataChannel("data")
        offer = await a.createOffer()
        await b.setRemoteDescription(offer)
        answer = await b.createAnswer()
        for description in (offer, answer):
            await asyncio.wait_for(exchange(binary, description), 6)
    finally:
        await a.close()
        await b.close()


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1]))
