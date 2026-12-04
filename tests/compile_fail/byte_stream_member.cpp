// pace::write on a stream type that cannot half-close. byte_stream is a constraint, so the compiler names the
// missing requirement.
// expect: shutdown_write
#include <pace/net.hpp>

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

pace::task<void> use(pipe_end& end)
{
    co_await pace::write(end, std::string("hello"));
}
