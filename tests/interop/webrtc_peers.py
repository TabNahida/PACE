"""Exercise aiortc SDP, aioice ICE and OpenSSL DTLS against pace_webrtc_peer.

Install aiortc==1.17.2, aioice==0.15.1 and pyOpenSSL==26.5.1 in a test venv. Only loopback is used.
"""
import asyncio
import importlib.metadata
import socket
import sys
from aioice import Candidate, Connection, stun
from aiortc import RTCConfiguration, RTCPeerConnection
from aiortc.rtcdtlstransport import RTCCertificate, SRTP_PROFILES, pack_dtls_records
from aiortc.sdp import SessionDescription
from OpenSSL import SSL


class LoopbackConnection(Connection):
    async def get_component_candidates(self, component, addresses, timeout=5):
        # Limit interface selection to the loopback used by the child process.
        return await super().get_component_candidates(component, ["127.0.0.1"], timeout)


async def encrypted_exchange(conn, identity, remote, server):
    # Use the pinned aiortc peer's DTLS context directly so no SCTP or SRTP
    # association is required. Authenticate its peer against the signaled leaf.
    tls = SSL.Connection(identity._create_ssl_context(SRTP_PROFILES), None)
    tls.set_ciphertext_mtu(1200)
    if server:
        tls.set_accept_state()
    else:
        tls.set_connect_state()

    async def flush():
        outgoing = bytearray()
        try:
            while True:
                outgoing.extend(tls.bio_read(65536))
        except SSL.WantReadError:
            pass
        for packet in pack_dtls_records(bytes(outgoing)):
            await conn.send(packet)

    lost = False
    while True:
        try:
            tls.do_handshake()
            await flush()
            break
        except SSL.WantReadError:
            await flush()
            packet = await conn.recv()
            # Drop PACE's initial ClientHello or ServerHello. Only PACE runs
            # a retransmission timer in this test.
            if not lost:
                assert packet[0] == 22 and packet[13] == (1 if server else 2)
                lost = True
                continue
            tls.bio_write(packet)
    assert lost and tls.get_protocol_version_name() == "DTLSv1.2"
    assert tls.get_cipher_name() == "ECDHE-ECDSA-AES128-GCM-SHA256"
    fingerprint, = [f.value for f in remote.fingerprints if f.algorithm == "sha-256"]
    assert tls.get_peer_certificate().digest("sha256").decode() == fingerprint
    tls.send(b"from OpenSSL")
    await flush()
    while True:
        try:
            assert tls.recv(1200) == b"from PACE"
            break
        except SSL.WantReadError:
            tls.bio_write(await conn.recv())


async def independent_agent(binary, description, dtls=False):
    parsed = SessionDescription.parse(description.sdp)
    ice = parsed.media[0].ice
    if dtls:
        identity = RTCCertificate.generateCertificate()
        parsed.media[0].dtls.fingerprints = identity.getFingerprints()
    conn = LoopbackConnection(ice_controlling=description.type == "offer", use_ipv6=False,
                              local_username=ice.usernameFragment, local_password=ice.password)
    peer = None
    try:
        await conn.gather_candidates()
        host, = conn.local_candidates
        assert host.host == "127.0.0.1"
        sdp = (str(parsed) if dtls else description.sdp) + f"a=candidate:{host.to_sdp()}\r\n"
        peer = await asyncio.create_subprocess_exec(binary, "--dtls" if dtls else "--echo", stdin=asyncio.subprocess.PIPE,
                                                     stdout=asyncio.subprocess.PIPE)
        peer.stdin.write(sdp.encode())
        peer.stdin.close()
        lines = []
        while (line := (await peer.stdout.readline()).strip()):
            lines.append(line.decode())
        media = SessionDescription.parse("\r\n".join(lines) + "\r\n").media[0]
        assert media.ice_options == "trickle" and not media.ice_candidates_complete
        assert not media.ice_candidates
        conn.remote_username = media.ice.usernameFragment
        conn.remote_password = media.ice.password
        line = (await peer.stdout.readline()).decode().strip()
        assert line.startswith("candidate:") and line.endswith(" ufrag " + conn.remote_username)
        candidate = Candidate.from_sdp(line.removeprefix("candidate:"))
        assert candidate.host == "127.0.0.1"
        await conn.add_remote_candidate(candidate)
        await conn.add_remote_candidate(None)
        await conn.connect()
        if dtls:
            await encrypted_exchange(conn, identity, media.dtls, description.type == "offer")
            assert await peer.wait() == 0
            print(description.type, "OpenSSL mutual DTLS with flight loss and bidirectional data passed")
            return
        assert await conn.recv() == b"ready"
        await conn.send(b"from aioice")
        assert await conn.recv() == b"from PACE"
        assert await peer.wait() == 0
        print(description.type, "aioice ICE agent nominated, bidirectional UDP passed")
    finally:
        await conn.close()
        if peer and peer.returncode is None:
            peer.kill()
            await peer.wait()


async def check_consent(sock, address, ice, probe, peer, expiry):
    loop = asyncio.get_running_loop()
    started = loop.time()
    transactions = {probe.transaction_id}
    last = started
    for i in range(4 if expiry else 2):
        data, sender = await asyncio.wait_for(loop.sock_recvfrom(sock, 2048), 8)
        now = loop.time()
        assert 3.8 <= now - last <= 7
        last = now
        check = stun.parse_message(data)
        assert sender == address and check.check_message_integrity(ice.password.encode())
        assert check.message_class == stun.Class.REQUEST and "USE-CANDIDATE" not in check.attributes
        assert check.transaction_id not in transactions
        transactions.add(check.transaction_id)
        assert check.attributes["USERNAME"] == probe.attributes["USERNAME"]
        if expiry:
            continue
        if i == 0:
            # A signed rejection for a different transaction cannot revoke consent.
            stale = stun.Message(stun.Method.BINDING, stun.Class.ERROR)
            stale.attributes["ERROR-CODE"] = (403, "Forbidden")
            stale.add_message_integrity(ice.password.encode())
            await loop.sock_sendto(sock, bytes(stale), address)
            reply = stun.Message(stun.Method.BINDING, stun.Class.RESPONSE, transaction_id=check.transaction_id)
            reply.attributes["XOR-MAPPED-ADDRESS"] = sender
        else:
            reply = stun.Message(stun.Method.BINDING, stun.Class.ERROR, transaction_id=check.transaction_id)
            reply.attributes["ERROR-CODE"] = (403, "Forbidden")
        reply.add_message_integrity(ice.password.encode())
        await loop.sock_sendto(sock, bytes(reply), address)
    assert await asyncio.wait_for(peer.wait(), 16 if expiry else 2) == 0
    elapsed = loop.time() - started
    if expiry:
        assert 29 <= elapsed <= 33
    print("consent", "expired" if expiry else "renewed then revoked", f"{elapsed:.2f}s")


async def exchange(binary, description, mode=None):
    ice = SessionDescription.parse(description.sdp).media[0].ice
    loop = asyncio.get_running_loop()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        sock.setblocking(False)
        sdp = description.sdp + f"a=candidate:1 1 udp 2130706431 127.0.0.1 {sock.getsockname()[1]} typ host\r\n"
        peer = await asyncio.create_subprocess_exec(binary, *([mode] if mode else []), stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE)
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
            assert "USE-CANDIDATE" not in probe.attributes
            if controlling:
                nominate = stun.Message(stun.Method.BINDING, stun.Class.REQUEST)
                for key in ("USERNAME", "PRIORITY", "ICE-CONTROLLING"):
                    nominate.attributes[key] = request.attributes[key]
                nominate.attributes["USE-CANDIDATE"] = None
                nominate.add_message_integrity(password.encode())
                await loop.sock_sendto(sock, bytes(nominate), address)
                data, sender = await loop.sock_recvfrom(sock, 2048)
                ack = stun.parse_message(data)
                assert sender == address and ack.check_message_integrity(password.encode())
                assert ack.transaction_id == nominate.transaction_id and ack.message_class == stun.Class.RESPONSE
                assert ack.attributes["XOR-MAPPED-ADDRESS"] == sock.getsockname()
            else:
                data, sender = await loop.sock_recvfrom(sock, 2048)
                nominate = stun.parse_message(data)
                assert sender == address and nominate.check_message_integrity(ice.password.encode())
                assert nominate.transaction_id != probe.transaction_id
                assert "USE-CANDIDATE" in nominate.attributes
                for key in ("USERNAME", "PRIORITY", "ICE-CONTROLLING"):
                    assert nominate.attributes[key] == probe.attributes[key]
                ack = stun.Message(stun.Method.BINDING, stun.Class.RESPONSE, transaction_id=nominate.transaction_id)
                ack.attributes["XOR-MAPPED-ADDRESS"] = sender
                ack.add_message_integrity(ice.password.encode())
                await loop.sock_sendto(sock, bytes(ack), address)
            if mode:
                await check_consent(sock, address, ice, probe, peer, mode == "--expiry")
            assert await peer.wait() == 0
            print(description.type, "UDP host/host", "authenticated and nominated")
        finally:
            if peer.returncode is None:
                peer.kill()
                await peer.wait()


async def main(binary):
    for name in ("aiortc", "aioice", "pyOpenSSL"):
        print(name, importlib.metadata.version(name))
    a, b = (RTCPeerConnection(RTCConfiguration(iceServers=[])) for _ in range(2))
    try:
        a.createDataChannel("data")
        offer = await a.createOffer()
        await b.setRemoteDescription(offer)
        answer = await b.createAnswer()
        for description in (offer, answer):
            await asyncio.wait_for(exchange(binary, description), 6)
            await asyncio.wait_for(independent_agent(binary, description), 8)
            await asyncio.wait_for(independent_agent(binary, description, dtls=True), 12)
        if "--consent" in sys.argv:
            await asyncio.wait_for(asyncio.gather(exchange(binary, offer, "--expiry"),
                                                  exchange(binary, answer, "--revoke")), 38)
    finally:
        await a.close()
        await b.close()


if __name__ == "__main__":
    asyncio.run(main(sys.argv[1]))
