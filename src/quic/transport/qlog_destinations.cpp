#include <pace/quic/qlog.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>

// Where qlog traces go: files in a directory (or $QLOGDIR), streams, or the application's writer. The protocol core
// only hands each record to the writer it opened.
namespace pace::quic::trace
{
qlog::qlog(writer_factory open)
    : factory_(std::move(open))
{
}

qlog qlog::directory(std::filesystem::path dir)
{
    return qlog(
        [dir = std::move(dir)](std::string_view name) -> writer
        {
            const std::filesystem::path basename(name);
            if (basename.empty() || basename.has_parent_path() || basename.has_root_path() || basename == "."
                || basename == "..")
            {
                return {};
            }
            auto path = dir / basename;
#ifdef _WIN32
            auto* handle = _wfopen(path.c_str(), L"wbx");
#else
            auto* handle = std::fopen(path.c_str(), "wbx");
#endif
            if (!handle)
            {
                return {};
            }
            auto file = std::shared_ptr<std::FILE>(handle, std::fclose);
            return [file](std::string_view record)
            {
                if (std::fwrite(record.data(), 1, record.size(), file.get()) != record.size()
                    || std::fflush(file.get()))
                {
                    throw std::system_error(std::make_error_code(std::errc::io_error), "qlog file write failed");
                }
            };
        }
    );
}

qlog qlog::streams(stream_factory open)
{
    return qlog(
        [open = std::move(open)](std::string_view filename) -> writer
        {
            auto stream = open(filename);
            if (!stream)
            {
                return {};
            }
            return [stream](std::string_view record)
            {
                stream->write(record.data(), static_cast<std::streamsize>(record.size()));
                if (!*stream)
                {
                    throw std::system_error(std::make_error_code(std::errc::io_error), "qlog stream write failed");
                }
            };
        }
    );
}

qlog::writer qlog::open(std::string_view name) const
{
    if (factory_)
    {
        return factory_(name);
    }
    if (const char* dir = std::getenv("QLOGDIR"); dir && *dir)
    {
        return directory(dir).open(name);
    }
    return {};
}
} // namespace pace::quic::trace
