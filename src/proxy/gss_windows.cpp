#include "proxy/gss_context.hpp"
#include "proxy/gss_token.hpp"
#if defined(PACE_HAS_SOCKS5_GSSAPI) && defined(_WIN32)
#include <array>
#include <limits>

namespace pace::proxy
{
namespace
{
void check(SECURITY_STATUS status)
{
    if (status != SEC_E_OK)
    {
        throw std::system_error(make_error_code(reply::denied), "SOCKS5 SSPI status " + std::to_string(status));
    }
}

SecBuffer buffer(std::string& bytes, unsigned long kind)
{
    return {static_cast<unsigned long>(bytes.size()), kind, bytes.data()};
}

std::string copy_buffer(const SecBuffer& data)
{
    return data.cbBuffer ? std::string(static_cast<char*>(data.pvBuffer), data.cbBuffer) : std::string{};
}
} // namespace

gss_context::gss_context(side role, std::string_view service, bool datagram)
    : role_(role)
    , datagram_(datagram)
    , principal_(service)
{
    if (auto split = principal_.find('@'); split != std::string_view::npos && principal_.find('/') == std::string::npos)
    {
        principal_[split] = '/';
    }
    TimeStamp expires{};
    std::string package = "Kerberos";
    check(AcquireCredentialsHandleA(
        nullptr,
        package.data(),
        role == side::client ? SECPKG_CRED_OUTBOUND : SECPKG_CRED_INBOUND,
        nullptr,
        nullptr,
        nullptr,
        nullptr,
        &credentials_,
        &expires
    ));
}

gss_context::~gss_context()
{
    if (initialized_)
    {
        DeleteSecurityContext(&context_);
    }
    FreeCredentialsHandle(&credentials_);
}

std::pair<bool, std::string> gss_context::step(std::string token)
{
    auto in = buffer(token, SECBUFFER_TOKEN);
    SecBufferDesc inputs{SECBUFFER_VERSION, 1, &in};
    SecBuffer out{0, SECBUFFER_TOKEN, nullptr};
    SecBufferDesc outputs{SECBUFFER_VERSION, 1, &out};
    unsigned long flags{};
    TimeStamp expires{};
    auto* old = initialized_ ? &context_ : nullptr;
    SECURITY_STATUS status{};
    if (role_ == side::client)
    {
        // Standard Kerberos confidentiality implicitly enables replay and sequence checks.
        // Confidentiality-only still protects messages and leaves ordering to PACE.
        const unsigned long request =
            ISC_REQ_MUTUAL_AUTH | ISC_REQ_INTEGRITY | ISC_REQ_ALLOCATE_MEMORY
            | (datagram_ ? ISC_REQ_CONFIDENTIALITY_ONLY
                         : ISC_REQ_CONFIDENTIALITY | ISC_REQ_REPLAY_DETECT | ISC_REQ_SEQUENCE_DETECT);
        status = InitializeSecurityContextA(
            &credentials_,
            old,
            principal_.data(),
            request,
            0,
            SECURITY_NETWORK_DREP,
            token.empty() ? nullptr : &inputs,
            0,
            &context_,
            &outputs,
            &flags,
            &expires
        );
    }
    else
    {
        // The acceptor does not know the SOCKS command during authentication.
        constexpr auto request =
            ASC_REQ_MUTUAL_AUTH | ASC_REQ_INTEGRITY | ASC_REQ_CONFIDENTIALITY | ASC_REQ_ALLOCATE_MEMORY;
        status = AcceptSecurityContext(
            &credentials_,
            old,
            &inputs,
            request,
            SECURITY_NETWORK_DREP,
            &context_,
            &outputs,
            &flags,
            &expires
        );
    }
    initialized_ = initialized_ || status == SEC_E_OK || status == SEC_I_CONTINUE_NEEDED;
    std::unique_ptr<void, decltype(&FreeContextBuffer)> owner(out.pvBuffer, FreeContextBuffer);
    if (status != SEC_I_CONTINUE_NEEDED)
    {
        check(status);
        const unsigned long required =
            role_ == side::client ? ISC_RET_INTEGRITY | ISC_RET_MUTUAL_AUTH : ASC_RET_INTEGRITY | ASC_RET_MUTUAL_AUTH;
        if ((flags & required) != required)
        {
            throw std::system_error(make_error_code(reply::denied));
        }
        static_assert(
            ISC_RET_SEQUENCE_DETECT == ASC_RET_SEQUENCE_DETECT && ISC_RET_REPLAY_DETECT == ASC_RET_REPLAY_DETECT
        );
        sequence_ = (flags & ISC_RET_SEQUENCE_DETECT) != 0;
        replay_ = (flags & ISC_RET_REPLAY_DETECT) != 0;
        if (role_ == side::server)
        {
            SecPkgContext_NamesA names{};
            check(QueryContextAttributesA(&context_, SECPKG_ATTR_NAMES, &names));
            std::unique_ptr<void, decltype(&FreeContextBuffer)> name(names.sUserName, FreeContextBuffer);
            user = names.sUserName;
        }
    }
    return {status == SEC_E_OK, copy_buffer(out)};
}

std::size_t gss_context::capacity(std::size_t wire, bool)
{
    SecPkgContext_Sizes sizes{};
    check(QueryContextAttributesA(&context_, SECPKG_ATTR_SIZES, &sizes));
    const auto overhead = static_cast<std::size_t>(sizes.cbSecurityTrailer) + sizes.cbBlockSize;
    return wire > overhead ? wire - overhead : 0;
}

std::string gss_context::wrap(std::string plain, bool encrypt)
{
    if (send_sequence_ > std::numeric_limits<unsigned long>::max())
    {
        throw std::system_error(make_error_code(reply::denied), "Kerberos UDP send sequence exhausted");
    }
    SecPkgContext_Sizes sizes{};
    check(QueryContextAttributesA(&context_, SECPKG_ATTR_SIZES, &sizes));
    std::string header(sizes.cbSecurityTrailer, 0);
    std::string padding(sizes.cbBlockSize, 0);
    std::array buffers{
        buffer(header, SECBUFFER_TOKEN),
        buffer(plain, SECBUFFER_DATA),
        buffer(padding, SECBUFFER_PADDING)
    };
    SecBufferDesc message{SECBUFFER_VERSION, 3, buffers.data()};
    // In confidentiality-only mode SSPI takes the sequence from the caller.
    // Count every wrap on this context, including the protected TCP setup records.
    check(EncryptMessage(
        &context_,
        encrypt ? 0 : SECQOP_WRAP_NO_ENCRYPT,
        &message,
        static_cast<unsigned long>(send_sequence_)
    ));
    if (datagram_ && role_ == side::client)
    {
        ++send_sequence_;
    }
    return copy_buffer(buffers[0]) + copy_buffer(buffers[1]) + copy_buffer(buffers[2]);
}

std::pair<bool, std::string> gss_context::unwrap(std::string token, bool datagram)
{
    const auto sequence = gss_token_sequence(token);
    std::array buffers{buffer(token, SECBUFFER_STREAM), SecBuffer{0, SECBUFFER_DATA, nullptr}};
    SecBufferDesc message{SECBUFFER_VERSION, 2, buffers.data()};
    unsigned long qop{};
    // An SSPI failure does not return authenticated plaintext.
    check(DecryptMessage(&context_, &message, 0, &qop));
    if (datagram && !sequence)
    {
        throw std::system_error(make_error_code(reply::denied), "missing Kerberos UDP wrap sequence");
    }
    check_sequence(sequence, datagram);
    return {qop != SECQOP_WRAP_NO_ENCRYPT, copy_buffer(buffers[1])};
}
} // namespace pace::proxy
#endif
