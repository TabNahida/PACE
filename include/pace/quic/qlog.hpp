#pragma once
#ifdef PACE_HAS_QUIC
#include <filesystem>
#include <functional>
#include <memory>
#include <ostream>
#include <string_view>

namespace pace::quic::trace
{
/// Where qlog traces go; set transport_options::qlog to one to enable tracing. Each connection opens one independent
/// writer. Writers run synchronously on its IO context, one JSON-SEQ record per call. The string_view is valid only
/// during that call. A writer that throws stops that connection's trace.
class qlog
{
public:
    using writer = std::function<void(std::string_view)>;
    using writer_factory = std::function<writer(std::string_view filename)>;
    using stream_factory = std::function<std::shared_ptr<std::ostream>(std::string_view filename)>;

    /// Writes one file per connection to the directory named by the QLOGDIR environment variable, if it is set.
    qlog() = default;
    /// Calls `open` once per connection with a suggested file name; an empty writer skips that connection.
    explicit qlog(writer_factory open);
    /// Writes one file per connection to `directory`.
    [[nodiscard]] static qlog directory(std::filesystem::path directory);
    /// Return a fresh stream per connection, e.g. std::ostringstream for in-memory traces.
    [[nodiscard]] static qlog streams(stream_factory open);
    /// The writer for one connection's trace; empty when nothing should be written.
    [[nodiscard]] writer open(std::string_view filename) const;

private:
    writer_factory factory_;
};
} // namespace pace::quic::trace
#endif
