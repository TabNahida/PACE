#include "webrtc/transport.hpp"

#include <algorithm>

namespace pace::webrtc::detail
{
using namespace tls::wire;

namespace
{
constexpr auto scheme = crypto::signature_scheme::ecdsa_p256_sha256;
constexpr auto group = crypto::named_group::p256;
constexpr auto hash = crypto::hash::sha256;
constexpr unsigned suite = 0xc02b;
constexpr auto alpn = octets(0, 7, 6, 'w', 'e', 'b', 'r', 't', 'c');

void require(bool valid, const char* reason, alert_description alert = alert_description::decode_error)
{
    if (!valid)
    {
        reject(reason, alert);
    }
}

bool contains(bytes list, unsigned width, unsigned wanted)
{
    reader input(list);
    bool result = false;
    while (!input.empty())
    {
        if (input.integer(width) == wanted)
        {
            result = true;
        }
    }
    return result;
}

buffer fragment_header(unsigned kind, std::size_t length, unsigned sequence, std::size_t offset = 0)
{
    auto result = buffer_of(kind);
    integer(result, 3, length);
    integer(result, 2, sequence);
    integer(result, 3, offset);
    return result;
}

void commit(buffer& transcript, unsigned kind, unsigned sequence, bytes body)
{
    // Hash the complete message with the canonical unfragmented DTLS header.
    append(transcript, fragment_header(kind, body.size(), sequence));
    vector(transcript, 3, body);
}

buffer key_proof(bytes client, bytes server, bytes params)
{
    auto result = copy(client);
    append(result, server);
    append(result, params);
    return result;
}

void verify(reader& input, bytes leaf, bytes message)
{
    require(input.integer(2) == static_cast<unsigned>(scheme), "unexpected DTLS signature scheme");
    const auto signature = input.vector(2);
    input.end();
    require(
        crypto::verify_signature(leaf, scheme, message, signature),
        "invalid DTLS signature",
        alert_description::decrypt_error
    );
}

void server_extensions(reader& input)
{
    bool ems = false;
    extensions(
        input,
        [&](unsigned type, bytes data)
        {
            switch (type)
            {
                case 23:
                    ems = data.empty();
                    break;
                case 0xff01:
                    require(std::ranges::equal(data, octets(0)), "invalid renegotiation info");
                    break;
                case 11:
                {
                    reader formats(data);
                    require(contains(formats.vector(1), 1, 0), "unsupported point format");
                    formats.end();
                    break;
                }
                case 16:
                    require(std::ranges::equal(data, alpn), "invalid DTLS ALPN");
                    break;
                default:
                    reject("unsolicited DTLS extension");
            }
        }
    );
    require(ems, "DTLS extended master secret required");
}
} // namespace

dtls_engine::dtls_engine(
    std::shared_ptr<const crypto::credentials> identity,
    const data_description& local,
    const data_description& peer
)
    : client_(local.setup == "active" || peer.setup == "passive")
    , expected_(client_ ? server_hello : client_hello)
    , identity_(std::move(identity))
    , peer_(peer)
{
    const auto& answer = local.setup == "actpass" ? peer : local;
    if ((local.setup != "actpass" && peer.setup != "actpass") || (answer.setup != "active" && answer.setup != "passive")
        || local.mid.empty() || local.mid != peer.mid || peer.fingerprint.size() != 95 || !identity_
        || !identity_->supports(scheme) || !matches_fingerprint(local, identity_->chain().front()))
    {
        throw std::invalid_argument("inconsistent DTLS descriptions or local identity");
    }
    if (client_)
    {
        client_random_.resize(32);
        crypto::random_bytes(client_random_);
        send_hello({});
    }
}

void dtls_engine::send_hello(bytes cookie)
{
    auto hello = buffer_of(0xfe, 0xfd);
    append(hello, client_random_);
    integer(hello, 1, 0);
    vector(hello, 1, cookie);
    vector(hello, 2, octets(0xc0, 0x2b));
    vector(hello, 1, octets(0));
    buffer ext;
    extension(ext, 0xff01, octets(0));
    extension(ext, 10, octets(0, 2, 0, 23));
    extension(ext, 11, octets(1, 0));
    extension(ext, 13, octets(0, 2, 4, 3));
    extension(ext, 23, {});
    extension(ext, 16, alpn);
    vector(hello, 2, ext);
    emit(client_hello, hello);
}

void dtls_engine::server_flight(bytes hello)
{
    reader input(hello);
    require(input.integer(2) == 0xfefd, "expected DTLS 1.2");
    client_random_ = copy(input.take(32));
    require(input.vector(1).size() <= 32 && input.vector(1).empty(), "unexpected DTLS cookie or session ID");
    const auto suites = input.vector(2);
    require(contains(suites, 2, suite) && contains(input.vector(1), 1, 0), "no compatible DTLS cipher");
    bool ems = false;
    bool curve = false;
    bool signature = false;
    bool formats = false;
    bool protocol = false;
    bool renegotiation = contains(suites, 2, 0xff);
    extensions(
        input,
        [&](unsigned type, bytes data)
        {
            reader field(data);
            switch (type)
            {
                case 23:
                    ems = true;
                    break;
                case 10:
                    curve = contains(field.vector(2), 2, static_cast<unsigned>(group));
                    break;
                case 13:
                    signature = contains(field.vector(2), 2, static_cast<unsigned>(scheme));
                    break;
                case 11:
                    require(contains(field.vector(1), 1, 0), "unsupported DTLS point format");
                    formats = true;
                    break;
                case 0xff01:
                    require(field.vector(1).empty(), "DTLS renegotiation unsupported");
                    renegotiation = true;
                    break;
                case 16:
                {
                    reader names(field.vector(2));
                    while (!names.empty())
                    {
                        if (chars(names.vector(1)) == "webrtc")
                        {
                            protocol = true;
                        }
                    }
                    require(protocol, "no compatible DTLS ALPN");
                    break;
                }
                default:
                    return;
            }
            field.end();
        }
    );
    require(ems && curve && signature, "missing DTLS EMS, P-256 or ECDSA");
    server_random_.resize(32);
    crypto::random_bytes(server_random_);
    auto response = buffer_of(0xfe, 0xfd);
    append(response, server_random_);
    append(response, octets(0, 0xc0, 0x2b, 0));
    buffer ext;
    extension(ext, 23, {});
    if (renegotiation)
    {
        extension(ext, 0xff01, octets(0));
    }
    if (formats)
    {
        extension(ext, 11, octets(1, 0));
    }
    if (protocol)
    {
        extension(ext, 16, alpn);
    }
    vector(response, 2, ext);
    emit(server_hello, response);
    send_certificate();
    exchange_.emplace(group);
    auto params = buffer_of(3, 0, 23);
    vector(params, 1, exchange_->offer());
    const auto signature_bytes = identity_->sign(scheme, key_proof(client_random_, server_random_, params));
    integer(params, 2, static_cast<unsigned>(scheme));
    vector(params, 2, signature_bytes);
    emit(server_key, params);
    emit(certificate_request, octets(1, 64, 0, 2, 4, 3, 0, 0));
    emit(server_done, {});
}

void dtls_engine::send_certificate()
{
    if (identity_->chain().size() > 16)
    {
        throw std::length_error("too many DTLS certificates");
    }
    buffer chain;
    buffer body;
    for (const auto& entry : identity_->chain())
    {
        if (entry.size() > hello_size_limit || chain.size() + entry.size() + 6 > hello_size_limit)
        {
            throw std::length_error("DTLS certificate chain too long");
        }
        vector(chain, 3, entry);
    }
    vector(body, 3, chain);
    emit(certificate, body);
}

void dtls_engine::client_flight()
{
    flight_.clear();
    send_certificate();
    exchange_.emplace(group);
    buffer key;
    vector(key, 1, exchange_->offer());
    emit(client_key, key);
    derive(server_share_);
    auto signature = buffer_of(4, 3);
    vector(signature, 2, identity_->sign(scheme, transcript_));
    emit(certificate_verify, signature);
    send_finished();
}

void dtls_engine::derive(bytes share)
{
    if (!exchange_)
    {
        reject("missing DTLS key exchange");
    }
    auto secret = exchange_->finish(share);
    exchange_.reset();
    // RFC 7627 session_hash includes ClientKeyExchange, excludes CertificateVerify.
    master_ = crypto::tls12_prf(hash, secret, "extended master secret", crypto::digest(hash, transcript_), 48);
    auto seed = server_random_;
    append(seed, client_random_);
    const auto keys = crypto::tls12_prf(hash, master_, "key expansion", seed, 40);
    auto install = [&](bool client, crypto::direction mode)
    {
        traffic value{crypto::aead(crypto::cipher::aes_128_gcm, mode, bytes(keys).subspan(client ? 0 : 16, 16)), {}};
        std::copy_n(keys.begin() + (client ? 32 : 36), 4, value.salt.begin());
        return value;
    };
    tx_.emplace(install(client_, crypto::direction::encrypt));
    rx_.emplace(install(!client_, crypto::direction::decrypt));
}

buffer dtls_engine::proof(bool client) const
{
    const auto* const label = client ? "client finished" : "server finished";
    return copy(crypto::tls12_prf(hash, master_, label, crypto::digest(hash, transcript_), 12));
}

void dtls_engine::send_finished()
{
    queue(20, 0, octets(1));
    emit(finished, proof(client_));
}

void dtls_engine::emit(unsigned type, bytes body)
{
    commit(transcript_, type, send_seq_, body);
    std::size_t offset = 0;
    do
    {
        const auto part = body.subspan(offset, std::min<std::size_t>(1100, body.size() - offset));
        auto fragment_bytes = fragment_header(type, body.size(), send_seq_, offset);
        vector(fragment_bytes, 3, part);
        queue(22, type == finished ? 1 : 0, fragment_bytes);
        offset += part.size();
    } while (offset < body.size());
    ++send_seq_;
}

void dtls_engine::consume(unsigned type, bytes body)
{
    reader input(body);
    if (type == hello_verify && expected_ == server_hello && recv_seq_ == 0)
    {
        const auto version = input.integer(2);
        auto cookie = input.vector(1);
        input.end();
        require((version == 0xfeff || version == 0xfefd) && !cookie.empty(), "invalid DTLS cookie challenge");
        flight_.clear();
        transcript_.clear();
        send_hello(cookie);
        return;
    }
    require(type == expected_, "unexpected DTLS handshake message");
    if (type == certificate_verify)
    {
        verify(input, certificates_.front(), transcript_);
    }
    if (type == finished)
    {
        require(
            crypto::constant_time_equal(body, proof(!client_)),
            "invalid DTLS Finished",
            alert_description::decrypt_error
        );
        commit(peer_finished_, type, recv_seq_, body);
    }
    commit(transcript_, type, recv_seq_, body);
    switch (type)
    {
        case client_hello:
            server_flight(body);
            expected_ = certificate;
            break;
        case server_hello:
            require(input.integer(2) == 0xfefd, "expected DTLS 1.2");
            server_random_ = copy(input.take(32));
            require(
                input.vector(1).size() <= 32 && input.integer(2) == suite && input.integer(1) == 0,
                "invalid DTLS cipher selection"
            );
            server_extensions(input);
            expected_ = certificate;
            break;
        case certificate:
        {
            reader chain(input.vector(3));
            input.end();
            while (!chain.empty())
            {
                const auto entry = chain.vector(3);
                require(!entry.empty() && certificates_.size() < 16, "invalid DTLS certificate chain");
                certificates_.push_back(copy(entry));
            }
            require(
                !certificates_.empty() && matches_fingerprint(peer_, certificates_.front()),
                "DTLS certificate does not match SDP fingerprint",
                alert_description::bad_certificate
            );
            expected_ = client_ ? server_key : client_key;
            break;
        }
        case server_key:
        {
            require(input.integer(1) == 3 && input.integer(2) == static_cast<unsigned>(group), "invalid DTLS group");
            server_share_ = copy(input.vector(1));
            const auto params = body.first(body.size() - input.remaining());
            verify(input, certificates_.front(), key_proof(client_random_, server_random_, params));
            expected_ = certificate_request;
            break;
        }
        case certificate_request:
        {
            require(
                contains(input.vector(1), 1, 64) && contains(input.vector(2), 2, static_cast<unsigned>(scheme)),
                "expected ECDSA certificate request"
            );
            reader authorities(input.vector(2));
            while (!authorities.empty())
            {
                authorities.vector(2);
            }
            input.end();
            expected_ = server_done;
            break;
        }
        case server_done:
            input.end();
            client_flight();
            expected_ = finished;
            break;
        case client_key:
        {
            const auto share = input.vector(1);
            input.end();
            derive(share);
            expected_ = certificate_verify;
            break;
        }
        case certificate_verify:
            expected_ = finished;
            break;
        case finished:
            flight_.clear();
            if (!client_)
            {
                send_finished();
            }
            expected_ = complete;
            master_.clear();
            identity_.reset();
            transcript_.clear();
            break;
        default:
            reject("unsupported DTLS handshake message");
    }
}

void dtls_engine::fragments(bytes payload, unsigned epoch)
{
    reader input(payload);
    while (!input.empty() && !ready())
    {
        const auto type = input.integer(1);
        const auto length = input.integer(3);
        const auto sequence = input.integer(2);
        const auto offset = input.integer(3);
        const auto part = input.vector(3);
        if (sequence < recv_seq_ || sequence > recv_seq_ + 5)
        {
            continue;
        }
        require(
            (type == finished) == (epoch == 1) && (type != finished || length == 12),
            "wrong DTLS handshake epoch or Finished length"
        );
        require(++fragments_ <= 512, "too many DTLS handshake fragments");
        pending_[sequence].add(type, length, offset, part);
        while (!ready() && !pending_.empty() && pending_.begin()->first == recv_seq_)
        {
            auto& next = pending_.begin()->second;
            if (!next.complete())
            {
                break;
            }
            consume(next.type, next.body);
            pending_.erase(pending_.begin());
            ++recv_seq_;
        }
        if (ready())
        {
            pending_.clear();
        }
    }
}
} // namespace pace::webrtc::detail
