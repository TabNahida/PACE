#include "proxy/gss_context.hpp"
#include "proxy/gss_token.hpp"
#if defined(PACE_HAS_SOCKS5_GSSAPI) && !defined(_WIN32)
namespace pace::proxy
{
namespace
{
void check(OM_uint32 status)
{
    if (status != GSS_S_COMPLETE)
    {
        throw std::system_error(make_error_code(reply::denied), "SOCKS5 GSS status " + std::to_string(status));
    }
}

struct buffer
{
    gss_buffer_desc value = GSS_C_EMPTY_BUFFER;
    buffer() = default;
    buffer(const buffer&) = delete;
    buffer& operator=(const buffer&) = delete;
    buffer(buffer&&) = delete;
    buffer& operator=(buffer&&) = delete;

    ~buffer()
    {
        OM_uint32 minor{};
        gss_release_buffer(&minor, &value);
    }

    std::string text() const
    {
        return value.length ? std::string(static_cast<char*>(value.value), value.length) : std::string{};
    }
};
} // namespace

gss_context::gss_context(side role, const std::string& service, bool datagram)
    : role_(role)
    , datagram_(datagram)
{
    if (role == side::client)
    {
        std::string name = service;
        gss_buffer_desc input{name.size(), name.data()};
        OM_uint32 minor{};
        check(gss_import_name(&minor, &input, GSS_C_NT_HOSTBASED_SERVICE, &principal_));
    }
}

gss_context::~gss_context()
{
    OM_uint32 minor{};
    gss_delete_sec_context(&minor, &context_, GSS_C_NO_BUFFER);
    gss_release_name(&minor, &principal_);
}

std::pair<bool, std::string> gss_context::step(std::string token)
{
    gss_buffer_desc input{token.size(), token.data()};
    buffer output;
    OM_uint32 minor{};
    OM_uint32 flags{};
    OM_uint32 status{};
    constexpr OM_uint32 required = GSS_C_MUTUAL_FLAG | GSS_C_INTEG_FLAG;
    if (role_ == side::client)
    {
        status = gss_init_sec_context(
            &minor,
            GSS_C_NO_CREDENTIAL,
            &context_,
            principal_,
            GSS_C_NO_OID,
            required | GSS_C_REPLAY_FLAG | GSS_C_CONF_FLAG | (datagram_ ? 0U : GSS_C_SEQUENCE_FLAG),
            0,
            GSS_C_NO_CHANNEL_BINDINGS,
            token.empty() ? GSS_C_NO_BUFFER : &input,
            nullptr,
            &output.value,
            &flags,
            nullptr
        );
    }
    else
    {
        status = gss_accept_sec_context(
            &minor,
            &context_,
            GSS_C_NO_CREDENTIAL,
            &input,
            GSS_C_NO_CHANNEL_BINDINGS,
            nullptr,
            nullptr,
            &output.value,
            &flags,
            nullptr,
            nullptr
        );
    }
    if (status == GSS_S_CONTINUE_NEEDED)
    {
        return {false, output.text()};
    }
    check(status);
    sequence_ = (flags & GSS_C_SEQUENCE_FLAG) != 0;
    replay_ = (flags & GSS_C_REPLAY_FLAG) != 0;
    // SSPI UDP initiators can use authenticated RFC 4121 sequences for replay protection.
    if ((flags & required) != required || (role_ == side::client && !replay_))
    {
        throw std::system_error(make_error_code(reply::denied), "missing GSS context flags");
    }
    if (role_ == side::server)
    {
        check(gss_inquire_context(&minor, context_, &principal_, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr));
        buffer display;
        check(gss_display_name(&minor, principal_, &display.value, nullptr));
        user = display.text();
    }
    return {true, output.text()};
}

std::size_t gss_context::capacity(std::size_t wire, bool encrypt)
{
    OM_uint32 minor{};
    OM_uint32 maximum{};
    check(gss_wrap_size_limit(&minor, context_, encrypt, GSS_C_QOP_DEFAULT, static_cast<OM_uint32>(wire), &maximum));
    return maximum;
}

std::string gss_context::wrap(std::string plain, bool encrypt)
{
    gss_buffer_desc input{plain.size(), plain.data()};
    buffer out;
    OM_uint32 minor{};
    int conf{};
    check(gss_wrap(&minor, context_, encrypt, GSS_C_QOP_DEFAULT, &input, &conf, &out.value));
    if (encrypt != static_cast<bool>(conf))
    {
        throw std::system_error(make_error_code(reply::denied));
    }
    return out.text();
}

std::pair<bool, std::string> gss_context::unwrap(std::string token, bool datagram)
{
    const auto sequence = gss_token_sequence(token);
    gss_buffer_desc input{token.size(), token.data()};
    buffer out;
    OM_uint32 minor{};
    int conf{};
    const auto status = gss_unwrap(&minor, context_, &input, &out.value, &conf, nullptr);
    // Some providers report ordering before authenticating and return no plaintext in that case.
    if (!datagram || !out.value.length || (status != GSS_S_GAP_TOKEN && (status != GSS_S_UNSEQ_TOKEN || !sequence)))
    {
        check(status);
    }
    check_sequence(sequence, datagram);
    return {conf != 0, out.text()};
}
} // namespace pace::proxy
#endif
