// TLS over a transport type that is not a byte_stream. The constructor is constrained, so the compiler names the
// missing requirement among the constructors it tried.
// expect: shutdown_write
#include <pace/tls.hpp>

struct pipe_end
{
    pace::task<std::size_t> read_some(std::span<std::byte>);
    pace::task<void> write_all(std::span<const std::byte>);
#ifdef PACE_FIXED
    pace::task<void> shutdown_write();
#endif
    void close() noexcept;
    pace::io_context& context() const noexcept;
};

void use(pipe_end end, pace::tls::config config)
{
    pace::tls::stream secure(std::move(end), std::move(config));
}
