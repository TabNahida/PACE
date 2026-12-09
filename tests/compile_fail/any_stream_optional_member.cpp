// An any_stream over a stream whose optional supports_concurrent_io() lacks noexcept, which would otherwise be
// ignored and read as concurrent.
// expect: pace::any_stream: an optional supports_concurrent_io() must be
#include <pace/net.hpp>

struct pipe_end
{
    pace::task<std::size_t> read_some(std::span<std::byte>);
    pace::task<void> write_all(std::span<const std::byte>);
    pace::task<void> shutdown_write();
    void close() noexcept;
    pace::io_context& context() const noexcept;
#ifdef PACE_FIXED
    bool supports_concurrent_io() const noexcept;
#else
    bool supports_concurrent_io() const;
#endif
};

pace::any_stream use(pipe_end end)
{
    return pace::any_stream(std::move(end));
}
