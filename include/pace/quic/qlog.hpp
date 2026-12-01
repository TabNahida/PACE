#pragma once
#ifdef PACE_QUIC_NATIVE
#include <filesystem>
#include <functional>
#include <memory>
#include <ostream>
#include <string_view>

namespace pace::quic::trace
{
// Select as Policies::trace to enable structured events. Each connection opens one
// independent writer. Writers run synchronously on its IO context, one JSON-SEQ
// record per call. The string_view is valid only during that call.
class qlog
{
public:
    using writer = std::function<void(std::string_view)>;
    using writer_factory = std::function<writer(std::string_view filename)>;
    using stream_factory = std::function<std::shared_ptr<std::ostream>(std::string_view filename)>;

    // With this policy explicitly selected, the default destination is QLOGDIR.
    qlog() = default;
    explicit qlog(writer_factory open);
    static qlog directory(std::filesystem::path directory);
    // Return a fresh stream per connection, e.g. std::ostringstream for in-memory traces.
    static qlog streams(stream_factory open);
    writer open(std::string_view filename) const;

private:
    writer_factory factory_;
};
} // namespace pace::quic::trace
#endif
