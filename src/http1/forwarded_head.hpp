#pragma once

#include <pace/http/body.hpp>
#include <pace/net/tcp.hpp>
#include "http/proxy_route.hpp"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace pace::http1
{
struct response_header_error
{
};

// Store end-to-end field lines directly in the downstream connection's buffer.
// Only a validated final head can start a fixed-length relay.
struct forwarded_head
{
    explicit forwarded_head(std::string& buffer)
        : bytes_(buffer)
    {
        bytes_.clear();
    }

    forwarded_head(const forwarded_head&) = delete;
    forwarded_head& operator=(const forwarded_head&) = delete;

    ~forwarded_head()
    {
        finish_observation(true);
        if (bytes_.capacity() > 16384)
        {
            std::string{}.swap(bytes_);
        }
    }

    http::detail::delivery_state* delivery = nullptr;

    void finish_observation(bool aborted) noexcept
    {
        if (auto state = std::move(observation))
        {
            state->outcome.aborted = aborted;
            state->transfer.relayed = relaying;
            if (delivery)
            {
                // A pre-commit exception may still be replaced by the HTTP server.
                if (!aborted)
                {
                    delivery->finish(false);
                }
                return;
            }
            state->settle_body();
            auto record = std::move(state->record);
            record->finish_http1(state->outcome, state->transfer);
        }
    }

    void begin()
    {
        bytes_.resize(prefix_space);
        dated = false;
        inline_size_ = 0;
    }

    void append(std::string_view name, std::string_view value)
    {
        if (name.size() == 4 && (name[0] | 0x20) == 'd' && (name[1] | 0x20) == 'a' && (name[2] | 0x20) == 't'
            && (name[3] | 0x20) == 'e')
        {
            dated = true;
        }
        bytes_.append(name).append(": ").append(value).append("\r\n");
    }

    // One copy from the completed upstream read into a single downstream send.
    // Bound both parts so a small response cannot grow a large header allocation.
    [[nodiscard]] bool try_append_body(std::string_view body)
    {
        constexpr std::size_t inline_limit = 2048;
        if (body.empty() || body.size() > inline_limit || bytes_.size() > inline_limit)
        {
            return false;
        }
        bytes_.append("\r\n").append(body);
        inline_size_ = body.size();
        return true;
    }

    [[nodiscard]] std::optional<std::size_t> inline_length() const noexcept
    {
        if (accepted && inline_size_)
        {
            return inline_size_;
        }
        return {};
    }

    std::string_view finish(std::string_view prefix)
    {
        if (!accepted)
        {
            return prefix;
        }
        prefix.remove_suffix(2); // The terminating empty line belongs after the forwarded fields.
        if (!inline_size_)
        {
            bytes_.append("\r\n");
        }
        if (prefix.size() > prefix_space)
        {
            bytes_.replace(0, prefix_space, prefix);
            return bytes_;
        }
        const auto start = prefix_space - prefix.size();
        std::copy(prefix.begin(), prefix.end(), bytes_.begin() + static_cast<std::ptrdiff_t>(start));
        return std::string_view(bytes_).substr(start);
    }

    // Accept fields after a successful buffered exchange or at relay commitment.
    bool accepted = false;
    using field_editor = std::function<void(unsigned, http::header_map&)>;
    const field_editor* edit = nullptr;

    // Only active middleware needs a link. The parser still reads its single
    // editor pointer. The innermost editor runs first, before relay commitment.
    struct scoped_edit
    {
        forwarded_head& owner;
        const field_editor* previous;
        bool called = false;
        field_editor chain;

        scoped_edit(forwarded_head& head, const field_editor& fn)
            : owner(head)
            , previous(head.edit)
            , chain(
                  [this, &fn](unsigned status, http::header_map& fields)
                  {
                      called = true;
                      fn(status, fields);
                      if (previous)
                      {
                          (*previous)(status, fields);
                      }
                  }
              )
        {
            owner.edit = &chain;
        }

        scoped_edit(const scoped_edit&) = delete;
        scoped_edit& operator=(const scoped_edit&) = delete;

        ~scoped_edit()
        {
            owner.edit = previous;
        }
    };

    std::shared_ptr<http::detail::proxy_observation> observation;
    static constexpr std::size_t relay_quantum = std::size_t{256} * 1024;
    std::size_t relay_threshold = 0;
    std::size_t relay_window = 64 * 1024;
    std::optional<std::chrono::milliseconds> idle, lifetime;
    std::function<task<void>(tcp::stream&, const http::response&, std::string&, std::size_t)> relay;
    bool relaying = false;
    bool writing_downstream = false;
    // The forwarded fields carry a Date, so the server adds none.
    bool dated = false;
    // The gateway passes the last exchange's hint in and keeps the next one only on success.
    bool compact_read = false;

private:
    static constexpr std::size_t prefix_space = 160;
    std::size_t inline_size_ = 0;
    std::string& bytes_;
};
} // namespace pace::http1
