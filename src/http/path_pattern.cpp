#include <pace/http/router.hpp>

#include <array>
#include <atomic>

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
#ifdef PACE_HAS_HTTP_REGEX
std::unique_ptr<RE2> compile_expression(std::string_view source)
{
    RE2::Options options;
    options.set_log_errors(false);
    options.set_encoding(RE2::Options::EncodingLatin1);
    auto expression = std::make_unique<RE2>(source, options);
    if (!expression->ok())
    {
        throw std::invalid_argument("invalid HTTP route expression: " + expression->error());
    }
    return expression;
}

// Find the end of a character class, including a literal initial ']' and POSIX classes.
std::size_t class_end(std::string_view text, std::size_t pos)
{
    if (text.substr(pos).starts_with('^'))
    {
        ++pos;
    }
    if (text.substr(pos).starts_with(']'))
    {
        ++pos;
    }
    for (; pos < text.size(); ++pos)
    {
        if (text[pos] == ']')
        {
            return pos;
        }
        if (text[pos] == '\\')
        {
            ++pos;
        }
        else if (text.substr(pos).starts_with("[:"))
        {
            if (const auto end = text.find(":]", pos + 2); end != std::string_view::npos)
            {
                pos = end + 1;
            }
        }
    }
    throw std::invalid_argument("unterminated HTTP route character class");
}

// The input starts after "{name:". Quantifiers and Unicode properties can
// contain balanced braces. Quoted text and character classes do not nest.
std::size_t expression_end(std::string_view text)
{
    std::size_t depth = 1;
    for (std::size_t pos = 0; pos < text.size(); ++pos)
    {
        if (text[pos] == '\\')
        {
            if (text.substr(pos).starts_with(R"(\Q)"))
            {
                const auto end = text.find(R"(\E)", pos + 2);
                if (end == std::string_view::npos)
                {
                    break;
                }
                pos = end + 1;
            }
            else
            {
                ++pos;
            }
        }
        else if (text[pos] == '[')
        {
            pos = class_end(text, pos + 1);
        }
        else if (text[pos] == '{')
        {
            ++depth;
        }
        else if (text[pos] == '}' && --depth == 0)
        {
            return pos;
        }
    }
    throw std::invalid_argument("unterminated HTTP route expression");
}

struct constraint
{
    std::string prefix;
    std::string suffix;
    std::unique_ptr<RE2> expression;

    std::string_view middle(std::string_view segment) const
    {
        if (!segment.starts_with(prefix) || !segment.ends_with(suffix)
            || segment.size() <= prefix.size() + suffix.size())
        {
            return {};
        }
        return segment.substr(prefix.size(), segment.size() - prefix.size() - suffix.size());
    }
};
#endif

// Immutable registration data. Never store views into a request or a per-connection match here.
struct path_pattern
{
    // Only the suffix after the indexed prefix needs interpreting. Each capture records
    // its step number, so a final parameter can borrow the remaining bytes directly.
    enum class kind
    {
        literal,
        parameter,
        tail
    };

    struct step
    {
        kind type;
        std::string literal;
#ifdef PACE_HAS_HTTP_REGEX
        std::unique_ptr<const constraint> rule{};

        bool operator==(const step& other) const
        {
            return type == other.type && literal == other.literal && (rule != nullptr) == (other.rule != nullptr)
                   && (!rule
                       || (rule->prefix == other.rule->prefix && rule->suffix == other.rule->suffix
                           && rule->expression->pattern() == other.rule->expression->pattern()));
        }
#else
        bool operator==(const step&) const = default;
#endif
    };

    std::vector<step> parts;
    std::vector<std::pair<std::string, std::size_t>> names;
    std::string prefix;
    bool constrained = false;

    void add_name(std::string_view name)
    {
        if (!identifier(name)
            || std::any_of(names.begin(), names.end(), [&](const auto& item) { return item.first == name; }))
        {
            throw std::invalid_argument("invalid or repeated HTTP path parameter");
        }
        names.emplace_back(name, parts.size());
    }

#ifdef PACE_HAS_HTTP_REGEX
    std::unique_ptr<RE2> expression;
    // An inferred prefix is just an index key. Only an explicit prefix is stripped.
    std::size_t strip = 0;
    std::string suffix;

    void compile(route_spec spec)
    {
        if (!spec.prefix.empty() && !spec.prefix.starts_with('/'))
        {
            throw std::invalid_argument("invalid literal part of HTTP regex route");
        }
        check_path_literal(spec.prefix);
        check_path_literal(spec.suffix);
        expression = compile_expression(spec.path);
        for (const auto& [name, index] : expression->NamedCapturingGroups())
        {
            names.emplace_back(name, static_cast<std::size_t>(index));
        }
        suffix = spec.suffix;
        if (!spec.prefix.empty())
        {
            prefix = spec.prefix;
            strip = prefix.size();
            return;
        }
        // A prefix common to both ends of the range is mandatory even with alternation.
        std::string low;
        std::string high;
        if (expression->PossibleMatchRange(&low, &high, 128))
        {
            prefix.assign(low.begin(), std::mismatch(low.begin(), low.end(), high.begin(), high.end()).first);
        }
    }

    void add_constraint(std::string_view before, std::string_view rest, std::string_view& path)
    {
        const auto end = expression_end(rest);
        const auto after = rest.substr(end + 1);
        const auto tail = after.substr(0, after.find('/'));
        if (end == 0 || before.starts_with(':') || before.starts_with('*')
            || before.find_first_of("{}") != std::string_view::npos
            || tail.find_first_of("{}") != std::string_view::npos)
        {
            throw std::invalid_argument("invalid HTTP route constraint");
        }
        check_path_literal(before);
        check_path_literal(tail);
        auto rule = std::make_unique<constraint>();
        rule->prefix = before;
        rule->suffix = tail;
        rule->expression = compile_expression(rest.substr(0, end));
        parts.push_back({kind::parameter, {}, std::move(rule)});
        constrained = true;
        path = after.substr(tail.size());
    }
#endif

    explicit path_pattern(route_spec spec)
    {
#ifdef PACE_HAS_HTTP_REGEX
        if (spec.regex)
        {
            compile(spec);
            return;
        }
#endif
        auto path = spec.path;
        while (!path.empty())
        {
            [[maybe_unused]] const auto remaining = path.substr(1);
            const auto part = take_segment(path);
            // A slash inside the expression (for example [^/]) is not a route separator.
            const auto open = part.find('{');
            if (open != std::string_view::npos)
            {
                const auto colon = part.find(':', open + 1);
                if (colon != std::string_view::npos)
                {
                    add_name(part.substr(open + 1, colon - open - 1));
#ifdef PACE_HAS_HTTP_REGEX
                    add_constraint(part.substr(0, open), remaining.substr(colon + 1), path);
                    continue;
#else
                    throw std::invalid_argument("HTTP route constraints require --http_regex=y");
#endif
                }
            }
            check_path_literal(part);
            if (part.starts_with(':') || (part.starts_with('{') && part.ends_with('}')))
            {
                add_name(part.starts_with(':') ? part.substr(1) : part.substr(1, part.size() - 2));
                parts.push_back({kind::parameter, {}});
            }
            else if (part == "*" && path.empty())
            {
                names.emplace_back("*", parts.size());
                parts.push_back({kind::tail, {}});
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
                else
                {
                    parts.push_back({kind::literal, std::string(part)});
                }
            }
        }
    }

    bool wildcard() const
    {
        return !parts.empty() && parts.back().type == kind::tail;
    }

    bool same_shape(const path_pattern& other) const
    {
#ifdef PACE_HAS_HTTP_REGEX
        if (expression || other.expression)
        {
            return expression && other.expression && strip == other.strip && suffix == other.suffix
                   && expression->pattern() == other.expression->pattern();
        }
#endif
        return parts == other.parts;
    }

    // The prefix index has checked the leading slash. A terminal * can consume zero bytes.
    bool matches_segments(std::string_view path) const
    {
        if (!constrained && parts.size() == 1)
        {
            return wildcard() || (path.size() > 1 && path.find('/', 1) == std::string_view::npos);
        }
        for (const auto& part : parts)
        {
            if (path.empty())
            {
                return false;
            }
            if (part.type == kind::tail)
            {
                return true;
            }
            const auto value = take_segment(path);
            if (part.type == kind::parameter ? value.empty() : value != part.literal)
            {
                return false;
            }
#ifdef PACE_HAS_HTTP_REGEX
            if (part.rule)
            {
                const auto middle = part.rule->middle(value);
                if (middle.empty() || !RE2::FullMatch(middle, *part.rule->expression))
                {
                    return false;
                }
            }
#endif
        }
        return path.empty();
    }
};

} // namespace

// Simple routes share this object across requests. For regex groups, store offsets so that copying
// or moving a short target never leaves captures pointing into another request's inline buffer.
struct path_binding
{
    const path_reference owned{this, false};
    std::shared_ptr<const path_pattern> pattern;

    // Explicit RE2 captures are request-local. Keep their names alongside
    // offsets so the compiled expression needs no per-request strong reference.
    struct capture
    {
        std::size_t offset;
        std::size_t length;
        std::string name{};
    };

    std::vector<capture> captures;
    mutable std::atomic<std::size_t> refs{1};

    explicit path_binding(std::shared_ptr<const path_pattern> rule)
        : pattern(std::move(rule))
    {
    }
};

path_match::path_match(std::unique_ptr<path_binding> binding) noexcept
    : ptr_(binding ? &binding.release()->owned : nullptr)
{
}

path_match::path_match(const path_match& other) noexcept
    : ptr_(other ? &other->owned : nullptr)
{
    if (ptr_)
    {
        ptr_->binding->refs.fetch_add(1, std::memory_order_relaxed);
    }
}

void path_match::release::drop(const path_binding* binding) noexcept
{
    if (binding->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
        delete binding;
    }
}

#ifdef PACE_HAS_HTTP_REGEX
static bool match_expression(const std::shared_ptr<const path_pattern>& pattern, std::string_view path, request* bind)
{
    if (!path.starts_with(pattern->prefix) || pattern->suffix.size() > path.size() - pattern->strip
        || !path.ends_with(pattern->suffix))
    {
        return false;
    }
    const auto* origin = path.data();
    path.remove_prefix(pattern->strip);
    path.remove_suffix(pattern->suffix.size());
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
    auto binding = std::make_unique<path_binding>(nullptr);
    binding->captures.reserve(static_cast<std::size_t>(count - 1));
    for (int i = 1; i < count; ++i)
    {
        const auto value = groups[i];
        const auto offset = value.empty() ? 0 : static_cast<std::size_t>(value.data() - origin);
        binding->captures.push_back({offset, value.size()});
    }
    for (const auto& [name, index] : pattern->names)
    {
        binding->captures[index - 1].name = name;
    }
    bind->matched_path = path_match(std::move(binding));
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
        const auto& group = groups[index - 1];
        return group.offset <= path.size() ? path.substr(group.offset, group.length) : std::string_view{};
    }
    const auto& pattern = *matched_path->pattern;
    if (index > pattern.names.size() || path.size() <= pattern.prefix.size())
    {
        return {};
    }
    path.remove_prefix(pattern.prefix.size());
    const auto position = pattern.names[index - 1].second;
    for (std::size_t i = 0; i < position && !path.empty(); ++i)
    {
        (void)take_segment(path);
    }
    if (path.empty())
    {
        return {};
    }
    const auto value = position + 1 == pattern.parts.size() ? path.substr(1) : take_segment(path);
#ifdef PACE_HAS_HTTP_REGEX
    if (const auto& rule = pattern.parts[position].rule)
    {
        return rule->middle(value);
    }
#endif
    return value;
}

std::string_view request::path_param(std::string_view name) const
{
    if (!matched_path || name.empty())
    {
        return {};
    }
    if (const auto& groups = matched_path->captures; !groups.empty())
    {
        for (std::size_t i = 0; i < groups.size(); ++i)
        {
            if (groups[i].name == name)
            {
                return path_capture(i + 1);
            }
        }
        return {};
    }
    const auto& names = matched_path->pattern->names;
    for (std::size_t i = 0; i < names.size(); ++i)
    {
        if (names[i].first == name)
        {
            return path_capture(i + 1);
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
    detail::path_match binding_;
    detail::streaming_function stream_;

    bool has_captures() const noexcept
    {
#ifdef PACE_HAS_HTTP_REGEX
        return binding_->pattern->expression && binding_->pattern->expression->NumberOfCapturingGroups() != 0;
#else
        return false;
#endif
    }

    bool borrow_binding(request& incoming) const
    {
        // A regex with captures already put its groups on the request.
        // Copies and moves of the request still acquire their own binding.
        if (has_captures())
        {
            return false;
        }
        if (!incoming.matched_path)
        {
            return true;
        }
        if (incoming.matched_path->pattern != binding_->pattern)
        {
            incoming.matched_path = binding_;
        }
        return false;
    }

    static response invoke_sync(const handler_base& self, request& incoming)
    {
        const auto& route = static_cast<const pattern_handler&>(self);
        const auto& inner = *detail::handler_access::get(route.inner_);
        if (route.borrow_binding(incoming))
        {
            const detail::path_match::scope binding(incoming.matched_path, route.binding_);
            return inner.call_sync(inner, incoming);
        }
        return inner.call_sync(inner, incoming);
    }

    static task<response> invoke_async(const handler_base& self, request& incoming, async_binding& active)
    {
        const auto& route = static_cast<const pattern_handler&>(self);
        const auto& inner = *detail::handler_access::get(route.inner_);
        if (route.borrow_binding(incoming))
        {
            active.emplace(incoming.matched_path, route.binding_);
        }
        return inner.start_async(inner, incoming, active);
    }

public:
    pattern_handler(handler inner, std::shared_ptr<const detail::path_pattern> pattern)
        : handler_base(inner && detail::handler_access::get(inner)->streams())
        , inner_(std::move(inner))
        , binding_(std::make_unique<detail::path_binding>(std::move(pattern)))
    {
        if (const auto* target = detail::handler_access::get(inner_))
        {
            if (target->call_sync)
            {
                call_sync = &pattern_handler::invoke_sync;
            }
            if (target->start_async)
            {
                start_async = &pattern_handler::invoke_async;
            }
        }
        if (streams())
        {
            stream_ = [handle = inner_, binding = binding_](request req, body_reader& reader, body_writer& writer)
            {
#ifdef PACE_HAS_HTTP_REGEX
                if (binding->pattern->expression && binding->pattern->expression->NumberOfCapturingGroups() != 0)
                {
                    if (!detail::match_expression(binding->pattern, path_of(req), &req))
                    {
                        throw std::logic_error("streaming HTTP regex changed during dispatch");
                    }
                }
                else
#endif
                {
                    req.matched_path = binding;
                }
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
        // match_expression already stored the selected groups on the request.
        if (has_captures())
        {
            return detail::handler_access::run(inner_, incoming, borrowed);
        }
        if (borrowed && !incoming.matched_path)
        {
            if (const auto* impl = detail::handler_access::get(inner_))
            {
                return impl->call_matched(incoming, binding_);
            }
        }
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

    const handler& inner() const noexcept
    {
        return inner_;
    }

    const std::shared_ptr<const detail::path_pattern>& pattern() const noexcept
    {
        return binding_->pattern;
    }
};
} // namespace

struct router::pattern_table
{
    struct group
    {
        std::shared_ptr<const detail::path_pattern> pattern;
        std::vector<route_entry> methods;
        std::size_t order;
    };

    // Only probe registered literal prefix lengths. Longer prefixes take precedence
    // for segments, whereas regex groups keep their global registration order.
    using buckets = std::unordered_map<std::string, std::vector<group>, path_hash, std::equal_to<>>;

    struct level
    {
        std::size_t length;
        buckets prefixes;
    };

    using index = std::vector<level>;

    // Insertions are cold. On dispatch skip the run of lengths too long for this path.
    static auto locate(auto& levels, std::size_t length)
    {
        return std::ranges::lower_bound(levels, length, std::greater<>{}, &level::length);
    }

    static std::span<const level> candidates(const index& levels, std::size_t max_length)
    {
        if (levels.empty() || levels.front().length <= max_length)
        {
            return levels;
        }
        const auto shortest = levels.back().length;
        if (shortest > max_length)
        {
            return {};
        }
        // Each length occurs once. A short target can only reach this many
        // levels at the end of the descending index. Gaps still need a search.
        const auto tail = std::span(levels).last(std::min(levels.size(), max_length - shortest + 1));
        if (tail.front().length <= max_length)
        {
            return tail;
        }
        return {locate(tail, max_length), tail.end()};
    }

    static std::vector<group>& register_prefix(index& levels, const std::string& prefix)
    {
        auto it = locate(levels, prefix.size());
        if (it == levels.end() || it->length != prefix.size())
        {
            it = levels.insert(it, level{prefix.size(), {}});
        }
        return it->prefixes[prefix];
    }

    index segments;
    index wildcards;
    index expressions;
    std::size_t next_order = 0;

    static bool more_specific(const group& left, const group& right)
    {
        const auto& a = left.pattern->parts;
        const auto& b = right.pattern->parts;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i)
        {
            if (a[i].type != b[i].type)
            {
                return a[i].type < b[i].type;
            }
        }
        return a.size() < b.size();
    }
};

void router::decorate_patterns(bool replace)
{
    auto next = std::make_shared<pattern_table>(*patterns_);
    for (auto* index : {&next->segments, &next->wildcards, &next->expressions})
    {
        for (auto& level : *index)
        {
            for (auto& [prefix, groups] : level.prefixes)
            {
                for (auto& group : groups)
                {
                    for (auto& entry : group.methods)
                    {
                        // add_pattern always puts the binder outside the handler. Individual
                        // methods can have different parameter names even for the same shape.
                        const auto* old =
                            static_cast<const pattern_handler*>(detail::handler_access::get(entry.handle));
                        entry.handle = detail::handler_access::make(
                            std::make_shared<pattern_handler>(decorate(old->inner(), replace), old->pattern())
                        );
                    }
                }
            }
        }
    }
    patterns_ = std::move(next);
}

router& router::add_pattern(std::string method, detail::route_spec spec, handler handle)
{
    if (dynamic_)
    {
        update([&](router& r) { r.add_pattern(std::move(method), spec, std::move(handle)); });
        return *this;
    }
    std::shared_ptr<const detail::path_pattern> pattern = std::make_shared<detail::path_pattern>(spec);
    if (!patterns_)
    {
        patterns_ = std::make_shared<pattern_table>();
    }
    else if (patterns_.use_count() != 1)
    {
        patterns_ = std::make_shared<pattern_table>(*patterns_);
    }
    auto& segments = pattern->wildcard() ? patterns_->wildcards : patterns_->segments;
    const bool uses_regex = spec.regex || pattern->constrained;
    auto& index = uses_regex ? patterns_->expressions : segments;
    auto& groups = pattern_table::register_prefix(index, pattern->prefix);
    auto found = std::find_if(
        groups.begin(),
        groups.end(),
        [&](const auto& group) { return group.pattern->same_shape(*pattern); }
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
    if (spec.regex && found != groups.end())
    {
        pattern = found->pattern;
    }
    auto adapted =
        detail::handler_access::make(std::make_shared<pattern_handler>(decorate(std::move(handle)), pattern));
    if (detail::handler_access::get(adapted)->streams())
    {
        stream_lengths_ = all_lengths;
    }
    route_entry entry{std::move(method), std::move(adapted)};
    if (found != groups.end())
    {
        append_method(found->methods, std::move(entry));
    }
    else
    {
        pattern_table::group group{std::move(pattern), {}, patterns_->next_order++};
        group.methods.push_back(std::move(entry));
        auto pos = uses_regex ? groups.end()
                              : std::upper_bound(groups.begin(), groups.end(), group, pattern_table::more_specific);
        groups.insert(pos, std::move(group));
    }
    return *this;
}

bool router::remove_pattern(std::string_view method, detail::route_spec spec)
{
    if (dynamic_)
    {
        return edit_removal([&](router& r) { return r.remove_pattern(method, spec); });
    }
    const detail::path_pattern pattern(spec);
    if (!patterns_)
    {
        return false;
    }
    if (patterns_.use_count() != 1)
    {
        patterns_ = std::make_shared<pattern_table>(*patterns_);
    }
    auto& segments = pattern.wildcard() ? patterns_->wildcards : patterns_->segments;
    auto& index = spec.regex || pattern.constrained ? patterns_->expressions : segments;
    const auto level = pattern_table::locate(index, pattern.prefix.size());
    if (level == index.end() || level->length != pattern.prefix.size())
    {
        return false;
    }
    const auto bucket = level->prefixes.find(pattern.prefix);
    if (bucket == level->prefixes.end())
    {
        return false;
    }
    auto& groups = bucket->second;
    const auto group =
        std::ranges::find_if(groups, [&](const auto& item) { return item.pattern->same_shape(pattern); });
    if (group == groups.end()
        || !std::erase_if(group->methods, [&](const route_entry& r) { return r.method == method; }))
    {
        return false;
    }
    if (group->methods.empty())
    {
        groups.erase(group);
    }
    if (groups.empty())
    {
        level->prefixes.erase(bucket);
    }
    if (level->prefixes.empty())
    {
        index.erase(level);
    }
    if (patterns_->segments.empty() && patterns_->wildcards.empty() && patterns_->expressions.empty())
    {
        patterns_.reset();
    }
    return true;
}

std::span<const router::route_entry> router::match_pattern(std::string_view path, [[maybe_unused]] request* bind) const
{
    if (!path.starts_with('/'))
    {
        return {};
    }
    for (const auto* index : {&patterns_->segments, &patterns_->wildcards})
    {
        for (const auto& [length, buckets] : pattern_table::candidates(*index, path.size() - 1))
        {
            if (path[length] != '/')
            {
                continue;
            }
            if (const auto it = buckets.find(path.substr(0, length)); it != buckets.end())
            {
                for (const auto& group : it->second)
                {
                    if (group.pattern->matches_segments(path.substr(length)))
                    {
                        return group.methods;
                    }
                }
            }
        }
    }
#ifdef PACE_HAS_HTTP_REGEX
    const pattern_table::group* best = nullptr;
    for (const auto& [length, buckets] : pattern_table::candidates(patterns_->expressions, path.size()))
    {
        if (const auto it = buckets.find(path.substr(0, length)); it != buckets.end())
        {
            for (const auto& group : it->second)
            {
                if (best && best->order < group.order)
                {
                    break;
                }
                const auto& rule = group.pattern;
                const bool matches = rule->constrained ? (length < path.size() && path[length] == '/'
                                                          && rule->matches_segments(path.substr(length)))
                                                       : detail::match_expression(rule, path, bind);
                if (matches)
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
