#pragma once

#include <pace/net/tcp.hpp>

namespace pace::local
{
/// Platform capabilities. Individual calls can still fail, e.g. due to filesystem permissions.
[[nodiscard]] bool supported() noexcept;
[[nodiscard]] bool peer_credentials_supported() noexcept;

struct credentials
{
    std::uint64_t uid;
    std::uint64_t gid;
};

/// Connected local byte stream. As for TCP, move only when idle and keep it alive through cancellation.
class stream
{
public:
    /// OS credentials at connection establishment. Throws on unavailable identity, never invents a UID.
    [[nodiscard]] credentials peer_credentials() const;

    [[nodiscard]] io_context& context() const noexcept
    {
        return transport_.context();
    }

    [[nodiscard]] native_socket_type native_handle() const noexcept
    {
        return transport_.native_handle();
    }

    [[nodiscard]] bool is_open() const noexcept
    {
        return transport_.is_open();
    }

    task<std::size_t> read_some(std::span<std::byte> buffer)
    {
        return transport_.read_some(buffer);
    }

    task<void> read_exact(std::span<std::byte> buffer)
    {
        return transport_.read_exact(buffer);
    }

    task<void> write_all(std::span<const std::byte> bytes)
    {
        return transport_.write_all(bytes);
    }

    task<void> shutdown_write()
    {
        return transport_.shutdown_write();
    }

    void close() noexcept
    {
        transport_.close();
    }

private:
    friend class listener;
    friend task<stream> connect(std::string);

    explicit stream(tcp::stream transport) noexcept
        : transport_(std::move(transport))
    {
    }

    stream(io_context& io, native_socket_type fd) noexcept
        : transport_(io, fd, address_family::unspecified)
    {
    }

    tcp::stream transport_;
};

/// Bind an unused absolute filesystem path in a private directory. Never removes a pre-existing entry.
/// One pending accept at a time. Closing cancels the wait and leaves accepted streams open.
class listener
{
public:
    listener(io_context& io, std::string path, int backlog = 128);
    ~listener();
    listener(listener&& other) noexcept;
    listener& operator=(listener&& other) noexcept;
    listener(const listener&) = delete;
    listener& operator=(const listener&) = delete;

    [[nodiscard]] bool is_open() const noexcept
    {
        return transport_.is_open();
    }

    [[nodiscard]] io_context& context() const noexcept
    {
        return transport_.context();
    }

    task<stream> accept();
    void close() noexcept;

private:
    tcp::listener transport_;
    std::string path_;
    std::uint64_t device_ = 0;
    std::uint64_t inode_ = 0;
};

[[nodiscard]] inline listener listen(io_context& io, std::string path, int backlog = 128)
{
    return {io, std::move(path), backlog};
}

[[nodiscard]] inline listener listen(std::string path, int backlog = 128)
{
    return listen(this_context(), std::move(path), backlog);
}

/// Connect on the current context. The task owns the pathname.
task<stream> connect(std::string path);
} // namespace pace::local
