#include <pace/http/router.hpp>

#include <array>
#include <map>

#ifdef PACE_HAS_HTTP_REGEX
#include <re2/re2.h>
#endif

namespace pace::http
{
namespace
{
std::string_view path_of(const request& req)
{
    return std::string_view(req.target).substr(0, req.target.find('?'));
}

// Leave the leading slash on the next segment. A trailing slash denotes an empty segment.
std::string_view take_segment(std::string_view& path)
{
    path.remove_prefix(1);
    const auto part = path.substr(0, path.find('/'));
    path.remove_prefix(part.size());
    return part;
}

bool identifier(std::string_view name)
{
    const auto letter = [](char c) { return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    return !name.empty() && letter(name.front())
           && std::all_of(name.begin(), name.end(), [&](char c) { return letter(c) || (c >= '0' && c <= '9'); });
}
} // namespace

namespace detail
{
namespace
{
// Immutable registration data. Never store views into a request or a per-connection match here.
struct path_pattern
{
    std::vector<std::string> parts;
    std::vector<std::pair<std::string, std::size_t>> names;
    std::string prefix;
#ifdef PACE_HAS_HTTP_REGEX
    std::unique_ptr<RE2> expression;

    void compile(std::string_view source)
    {
        RE2::Options options;
        options.set_log_errors(false);
        options.set_encoding(RE2::Options::EncodingLatin1);
        expression = std::make_unique<RE2>(source, options);
        if (!expression->ok())
        {
            throw std::invalid_argument("invalid HTTP route expression: " + expression->error());
        }
        for (const auto& [name, index] : expression->NamedCapturingGroups())
        {
            names.emplace_back(name, static_cast<std::size_t>(index));
        }
        // A prefix common to both ends of the range is mandatory even with alternation.
        std::string low;
        std::string high;
        if (expression->PossibleMatchRange(&low, &high, 128))
        {
            prefix.assign(low.begin(), std::mismatch(low.begin(), low.end(), high.begin(), high.end()).first);
        }
    }
#endif

    explicit path_pattern(std::string_view path, bool regex)
    {
#ifdef PACE_HAS_HTTP_REGEX
        if (regex)
        {
            compile(path);
            return;
        }
#else
        (void)regex;
#endif
        while (!path.empty())
        {
            auto part = take_segment(path);
            if (part.starts_with(':') || (part.starts_with('{') && part.ends_with('}')))
            {
                auto name = part.starts_with(':') ? part.substr(1) : part.substr(1, part.size() - 2);
                if (!identifier(name)
                    || std::any_of(names.begin(), names.end(), [&](const auto& item) { return item.first == name; }))
                {
                    throw std::invalid_argument("invalid or repeated HTTP path parameter");
                }
                names.emplace_back(name, parts.size());
                parts.emplace_back(":");
            }
            else
            {
                if (part.starts_with('*') || part.find_first_of("{}") != std::string_view::npos)
                {
                    throw std::invalid_argument("invalid HTTP route segment");
                }
                if (names.empty())
                {
                    prefix += '/';
                    prefix += part;
                }
                parts.emplace_back(part);
            }
        }
    }

    bool matches_segments(std::string_view path) const
    {
        for (const auto& part : parts)
        {
            if (path.empty())
            {
                return false;
            }
            const auto value = take_segment(path);
            if (part == ":" ? value.empty() : value != part)
            {
                return false;
            }
        }
        return path.empty();
    }
};

} // namespace

// Simple routes share this object across requests. For regex groups, store offsets so that copying
// or moving a short target never leaves captures pointing into another request's inline buffer.
struct path_binding
{
    std::shared_ptr<const path_pattern> pattern;
    std::vector<std::pair<std::size_t, std::size_t>> captures;
};

#ifdef PACE_HAS_HTTP_REGEX
static bool match_expression(const std::shared_ptr<const path_pattern>& pattern, std::string_view path, request* bind)
{
    if (!path.starts_with(pattern->prefix))
    {
        return false;
    }
    const auto& expression = *pattern->expression;
    if (!bind || expression.NumberOfCapturingGroups() == 0)
    {
        return RE2::FullMatch(path, expression);
    }
    const int count = expression.NumberOfCapturingGroups() + 1;
    std::array<absl::string_view, 8> local;
    std::vector<absl::string_view> extra;
    auto* groups = local.data();
    if (std::cmp_greater(count, local.size()))
    {
        extra.resize(static_cast<std::size_t>(count));
        groups = extra.data();
    }
    if (!expression.Match(path, 0, path.size(), RE2::ANCHOR_BOTH, groups, count))
    {
        return false;
    }
    auto binding = std::make_shared<path_binding>();
    binding->pattern = pattern;
    binding->captures.reserve(static_cast<std::size_t>(count - 1));
    for (int i = 1; i < count; ++i)
    {
        const auto value = groups[i];
        const auto offset = value.empty() ? 0 : static_cast<std::size_t>(value.data() - path.data());
        binding->captures.emplace_back(offset, value.size());
    }
    bind->matched_path = std::move(binding);
    return true;
}
#endif
} // namespace detail

std::string_view request::path_capture(std::size_t index) const
{
    if (!matched_path)
    {
        return {};
    }
    auto path = path_of(*this);
    if (index == 0)
    {
        return path;
    }
    const auto& groups = matched_path->captures;
    if (!groups.empty())
    {
        if (index > groups.size())
        {
            return {};
        }
        const auto [offset, length] = groups[index - 1];
        return offset <= path.size() ? path.substr(offset, length) : std::string_view{};
    }
    const auto& names = matched_path->pattern->names;
    if (index > names.size())
    {
        return {};
    }
    const auto position = names[index - 1].second;
    for (std::size_t i = 0; !path.empty(); ++i)
    {
        const auto segment = take_segment(path);
        if (i == position)
        {
            return segment;
        }
    }
    return {};
}

std::string_view request::path_param(std::string_view name) const
{
    if (matched_path)
    {
        std::size_t ordinal = 0;
        for (const auto& [key, position] : matched_path->pattern->names)
        {
            ++ordinal;
            if (key == name)
            {
                return path_capture(matched_path->captures.empty() ? ordinal : position);
            }
        }
    }
    return {};
}

namespace
{
// Bind metadata at invocation, not when probing the const request head for a streaming handler.
class pattern_handler final : public detail::handler_base
{
    handler inner_;
    std::shared_ptr<const detail::path_binding> binding_;
    detail::streaming_function stream_;

public:
    pattern_handler(handler inner, std::shared_ptr<const detail::path_pattern> pattern)
        : handler_base(inner && detail::handler_access::get(inner)->streams())
        , inner_(std::move(inner))
        , binding_(std::make_shared<detail::path_binding>(detail::path_binding{std::move(pattern), {}}))
    {
        if (streams())
        {
            stream_ = [handle = inner_, binding = binding_](request req, body_reader& reader, body_writer& writer)
            {
                req.matched_path = binding;
#ifdef PACE_HAS_HTTP_REGEX
                if (binding->pattern->expression && binding->pattern->expression->NumberOfCapturingGroups() != 0)
                {
                    (void)detail::match_expression(binding->pattern, path_of(req), &req);
                }
#endif
                const auto* route = detail::select_stream(handle, req);
                if (!route)
                {
                    throw std::logic_error("streaming HTTP route changed during dispatch");
                }
                return (*route)(std::move(req), reader, writer);
            };
        }
    }

    task<response> call(request& incoming, bool borrowed) const override
    {
        if (!incoming.matched_path || incoming.matched_path->pattern != binding_->pattern)
        {
            incoming.matched_path = binding_;
        }
        return detail::handler_access::run(inner_, incoming, borrowed);
    }

    const detail::streaming_function* stream_for(const request& incoming) const override
    {
        return detail::select_stream(inner_, incoming) ? &stream_ : nullptr;
    }
};
} // namespace

struct router::pattern_table
{
    struct group
    {
        std::shared_ptr<const detail::path_pattern> pattern;
        std::vector<route> methods;
        std::size_t order;
    };

    // Only probe registered literal prefix lengths. Longer prefixes take precedence
    // for segments, whereas regex groups keep their global registration order.
    using buckets = std::map<std::string, std::vector<group>, std::less<>>;
    using index = std::map<std::size_t, buckets, std::greater<>>;
    index segments;
    index expressions;
    std::size_t next_order = 0;

    static bool more_specific(const group& left, const group& right)
    {
        const auto& a = left.pattern->parts;
        const auto& b = right.pattern->parts;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i)
        {
            if ((a[i] == ":") != (b[i] == ":"))
            {
                return b[i] == ":";
            }
        }
        return a.size() < b.size();
    }
};

router& router::add_pattern(std::string method, std::string path, handler handle, bool regex)
{
    std::shared_ptr<const detail::path_pattern> pattern = std::make_shared<detail::path_pattern>(path, regex);
    if (!routes_)
    {
        routes_ = std::make_shared<std::vector<route>>();
    }
    if (!patterns_)
    {
        patterns_ = std::make_shared<pattern_table>();
    }
    else if (patterns_.use_count() != 1)
    {
        patterns_ = std::make_shared<pattern_table>(*patterns_);
    }
    auto& index = regex ? patterns_->expressions : patterns_->segments;
    auto& groups = index[pattern->prefix.size()][pattern->prefix];
    auto found = std::find_if(
        groups.begin(),
        groups.end(),
        [&](const auto& group)
        { return regex ? group.methods.front().path == path : group.pattern->parts == pattern->parts; }
    );
    if (found != groups.end()
        && std::any_of(
            found->methods.begin(),
            found->methods.end(),
            [&](const auto& entry) { return entry.method == method; }
        ))
    {
        throw std::invalid_argument("duplicate route");
    }
    if (regex && found != groups.end())
    {
        pattern = found->pattern;
    }
    auto adapted = detail::handler_access::make(std::make_shared<pattern_handler>(std::move(handle), pattern));
    streaming_ = streaming_ || detail::handler_access::get(adapted)->streams();
    route entry{std::move(method), regex ? std::move(path) : std::string{}, std::move(adapted)};
    if (found != groups.end())
    {
        found->methods.push_back(std::move(entry));
    }
    else
    {
        pattern_table::group group{std::move(pattern), {}, patterns_->next_order++};
        group.methods.push_back(std::move(entry));
        auto pos =
            regex ? groups.end() : std::upper_bound(groups.begin(), groups.end(), group, pattern_table::more_specific);
        groups.insert(pos, std::move(group));
    }
    return *this;
}

std::span<const router::route> router::match_pattern(std::string_view path, [[maybe_unused]] request* bind) const
{
    if (!path.starts_with('/'))
    {
        return {};
    }
    for (const auto& [length, buckets] : patterns_->segments)
    {
        if (path.size() <= length || path[length] != '/')
        {
            continue;
        }
        if (const auto it = buckets.find(path.substr(0, length)); it != buckets.end())
        {
            for (const auto& group : it->second)
            {
                if (group.pattern->matches_segments(path))
                {
                    return group.methods;
                }
            }
        }
    }
#ifdef PACE_HAS_HTTP_REGEX
    const pattern_table::group* best = nullptr;
    for (const auto& [length, buckets] : patterns_->expressions)
    {
        if (length > path.size())
        {
            continue;
        }
        if (const auto it = buckets.find(path.substr(0, length)); it != buckets.end())
        {
            for (const auto& group : it->second)
            {
                if (best && best->order < group.order)
                {
                    break;
                }
                if (detail::match_expression(group.pattern, path, bind))
                {
                    best = &group;
                    break;
                }
            }
        }
    }
    if (best)
    {
        return best->methods;
    }
#endif
    return {};
}
} // namespace pace::http
