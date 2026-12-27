#include <pace/net/local.hpp>
#include "net/adopt_socket.hpp"
#include "net/socket_result.hpp"

#include <limits>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <sys/un.h>
#endif

namespace pace::local
{
namespace
{
#if !defined(_WIN32)
sockaddr_un local_address(const std::string& path)
{
    sockaddr_un result{};
    if (!path.starts_with('/') || path.size() >= sizeof(result.sun_path) || path.find('\0') != std::string::npos)
    {
        throw std::invalid_argument("expected an absolute Unix socket path that fits sun_path");
    }
    result.sun_family = AF_UNIX;
#if defined(__APPLE__) || defined(__FreeBSD__)
    result.sun_len = sizeof(result);
#endif
    std::memcpy(result.sun_path, path.c_str(), path.size() + 1);
    return result;
}

int open_socket()
{
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
    constexpr int type = SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK;
#else
    constexpr int type = SOCK_STREAM;
#endif
    const auto fd = ::socket(AF_UNIX, type, 0);
    if (fd < 0)
    {
        net::throw_socket_error("socket(AF_UNIX)");
    }
    return fd;
}
#else
[[noreturn]] void unsupported()
{
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "local streams");
}
#endif
} // namespace

bool supported() noexcept
{
#if defined(_WIN32)
    return false;
#else
    return true;
#endif
}

bool peer_credentials_supported() noexcept
{
#if (defined(__linux__) && defined(SO_PEERCRED)) || defined(__APPLE__) || defined(__FreeBSD__)
    return true;
#else
    return false;
#endif
}

credentials stream::peer_credentials() const
{
    if (auto error = net::socket_state(context(), native_handle()))
    {
        throw std::system_error(error);
    }
#if defined(__linux__) && defined(SO_PEERCRED)
    ucred peer{};
    socklen_t size = sizeof(peer);
    if (::getsockopt(native_handle(), SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0)
    {
        net::throw_socket_error("SO_PEERCRED");
    }
    if (size != sizeof(peer) || peer.uid == std::numeric_limits<uid_t>::max()
        || peer.gid == std::numeric_limits<gid_t>::max())
    {
        throw std::system_error(std::make_error_code(std::errc::no_message_available), "SO_PEERCRED");
    }
    return {peer.uid, peer.gid};
#elif defined(__APPLE__) || defined(__FreeBSD__)
    uid_t uid{};
    gid_t gid{};
    if (::getpeereid(native_handle(), &uid, &gid) != 0)
    {
        net::throw_socket_error("getpeereid");
    }
    return {uid, gid};
#else
    throw std::system_error(std::make_error_code(std::errc::operation_not_supported), "peer credentials");
#endif
}

listener::listener(io_context& io, std::string path, int backlog)
    : transport_(io, invalid_socket, address_family::unspecified)
    , path_(std::move(path))
{
#if defined(_WIN32)
    (void)backlog;
    unsupported();
#else
    if (backlog <= 0)
    {
        throw std::invalid_argument("local backlog must be positive");
    }
    auto address = local_address(path_);
    transport_ = tcp::listener(io, open_socket(), address_family::unspecified);
    const int fd = transport_.native_handle();
    net::configure_stream(fd);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
        net::throw_socket_error("bind(AF_UNIX)");
    }
    struct stat status{};
    if (::lstat(path_.c_str(), &status) != 0)
    {
        net::throw_socket_error("lstat(AF_UNIX)");
    }
    if (!S_ISSOCK(status.st_mode))
    {
        throw std::system_error(std::make_error_code(std::errc::not_a_socket));
    }
    device_ = static_cast<std::uint64_t>(status.st_dev);
    inode_ = status.st_ino;
    if (::listen(fd, backlog) != 0)
    {
        const auto error = net::socket_error_code(errno);
        close();
        throw std::system_error(error, "listen(AF_UNIX)");
    }
#endif
}

listener::~listener()
{
    close();
}

listener::listener(listener&& other) noexcept = default;

listener& listener::operator=(listener&& other) noexcept
{
    if (this != &other)
    {
        close();
        transport_ = std::move(other.transport_);
        path_ = std::move(other.path_);
        device_ = other.device_;
        inode_ = other.inode_;
    }
    return *this;
}

void listener::close() noexcept
{
#if !defined(_WIN32)
    if (transport_.is_open())
    {
        // The parent must be trusted. Never unlink a file or another listener installed at this path.
        struct stat status{};
        if (::lstat(path_.c_str(), &status) == 0 && S_ISSOCK(status.st_mode) && std::cmp_equal(status.st_dev, device_)
            && status.st_ino == inode_)
        {
            ::unlink(path_.c_str());
        }
    }
#endif
    transport_.close();
}

task<stream> listener::accept()
{
    co_return stream(co_await transport_.accept());
}

task<stream> connect(std::string path)
{
    (co_await this_task::cancellation()).throw_if_cancelled();
#if defined(_WIN32)
    (void)path;
    unsupported();
#else
    auto& io = this_context();
    auto address = local_address(path);
    stream connection(io, open_socket());
    const int fd = connection.native_handle();
    net::configure_stream(fd);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
        // A full Unix listen queue can return EAGAIN without initiating a connection.
        if (errno != EINPROGRESS && errno != EINTR)
        {
            net::throw_socket_error("connect(AF_UNIX)");
        }
        co_await io.wait_writable(fd);
        if (const int error = net::socket_option(fd, SOL_SOCKET, SO_ERROR))
        {
            throw std::system_error(net::socket_error_code(error), "connect(AF_UNIX)");
        }
    }
    co_return std::move(connection);
#endif
}
} // namespace pace::local
