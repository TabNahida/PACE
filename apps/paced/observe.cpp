#include "observe.hpp"

#include <pace/gateway/observer.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace paced
{
namespace
{
namespace http = pace::http;
using namespace std::chrono;
using counter = std::atomic<std::uint64_t>;
constexpr auto relaxed = std::memory_order_relaxed;

void append_json(std::string& out, std::string_view value, bool utf8 = false)
{
    out += '"';
    std::size_t start = 0;
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c != '"' && c != '\\' && c >= 32 && (utf8 || c < 127))
        {
            continue;
        }
        out += value.substr(start, i - start);
        start = i + 1;
        if (c == '"' || c == '\\')
        {
            out += '\\';
            out += value[i];
        }
        else
        {
            constexpr char digits[] = "0123456789abcdef";
            out += "\\u00";
            out += digits[c / 16];
            out += digits[c % 16];
        }
    }
    out += value.substr(start);
    out += '"';
}

void append_number(std::string& out, auto value)
{
    std::array<char, 32> digits{};
    const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), value).ptr;
    out.append(digits.data(), end);
}

std::string quoted_json(std::string_view value, bool utf8)
{
    std::string out;
    append_json(out, value, utf8);
    return out;
}

struct entry
{
    // These labels outlive the log thread. Only the bounded request fields need copies.
    std::string_view site, prefix;
    std::string method, path, version, peer;
    std::size_t upstream = 0;
    unsigned status = 0;
    bool reused = false, hit = false, aborted = false;
    std::int64_t timestamp = 0, duration = 0;
    std::optional<pace::gateway::http1_transfer> transfer;
};

class access_log
{
    std::mutex mutex_;
    std::condition_variable ready_;
    // Both buffers retain their storage across swaps. Enqueue never allocates under the lock.
    std::vector<entry> queue_, batch_;
    std::size_t capacity_ = 0, batch_size_ = 1;
    std::size_t wake_at_ = 1;
    bool closed_ = false;
    std::ofstream file_;
    std::thread thread_;

    bool take_batch()
    {
        std::unique_lock lock(mutex_);
        // After a write, wait for the threshold without a second wakeup on
        // the first entry. One empty window puts the writer back to sleep.
        while (!closed_ && queue_.size() < batch_size_)
        {
            if (wake_at_ == 1 && queue_.empty())
            {
                ready_.wait(lock, [&] { return closed_ || !queue_.empty(); });
                continue;
            }
            wake_at_ = batch_size_;
            ready_.wait_for(lock, milliseconds(10), [&] { return closed_ || queue_.size() >= batch_size_; });
            if (!queue_.empty())
            {
                break;
            }
            wake_at_ = 1;
        }
        wake_at_ = 0; // No producer notification needed while writing.
        batch_.swap(queue_);
        return !batch_.empty();
    }

    void run()
    {
        constexpr std::size_t flush_bytes = std::size_t{64} * 1024;
        std::string output;
        output.reserve(flush_bytes);
        while (take_batch())
        {
            for (const auto& row : batch_)
            {
                output += '{';
                if (!row.peer.empty())
                {
                    output += "\"client_ip\":";
                    append_json(output, row.peer);
                    output += ',';
                }
                output += "\"time_ms\":";
                append_number(output, row.timestamp);
                output += ",\"site\":";
                append_json(output, row.site, true);
                output += ",\"method\":";
                append_json(output, row.method);
                output += ",\"path\":";
                append_json(output, row.path);
                output += ",\"protocol\":";
                append_json(output, row.version);
                output += ",\"status\":";
                append_number(output, row.status);
                output += ",\"duration_us\":";
                append_number(output, row.duration);
                output += ",\"prefix\":";
                append_json(output, row.prefix, true);
                output += ",\"upstream\":";
                append_number(output, row.upstream);
                output += row.reused ? ",\"reused\":true" : ",\"reused\":false";
                output += row.hit ? ",\"cache_hit\":true" : ",\"cache_hit\":false";
                if (row.transfer)
                {
                    output += ",\"bytes_sent\":";
                    append_number(output, row.transfer->bytes_sent);
                    output += ",\"body_bytes_sent\":";
                    append_number(output, row.transfer->body_bytes_sent);
                    output += row.transfer->relayed ? ",\"relayed\":true" : ",\"relayed\":false";
                }
                output += row.aborted ? ",\"aborted\":true}\n" : ",\"aborted\":false}\n";
                if (output.size() >= flush_bytes || &row == &batch_.back())
                {
                    file_.write(output.data(), static_cast<std::streamsize>(output.size()));
                    output.clear();
                }
            }
            file_.flush();
            if (!file_)
            {
                failed.fetch_add(batch_.size(), relaxed);
            }
            batch_.clear();
        }
    }

public:
    counter dropped{}, failed{};
    bool client_ip = false;

    void start(const settings& options)
    {
        client_ip = options.client_ip;
        file_.open(options.access_log, std::ios::app);
        if (!file_)
        {
            throw std::runtime_error("cannot open access_log: " + options.access_log.string());
        }
        capacity_ = options.capacity;
        batch_size_ = std::clamp<std::size_t>(capacity_ / 2, 1, 512);
        queue_.reserve(capacity_);
        batch_.reserve(capacity_);
        thread_ = std::thread([this] { run(); });
    }

    void submit(entry&& row) noexcept
    {
        try
        {
            bool wake;
            {
                std::scoped_lock lock(mutex_);
                if (queue_.size() == capacity_)
                {
                    dropped.fetch_add(1, relaxed);
                    return;
                }
                queue_.push_back(std::move(row));
                wake = queue_.size() == wake_at_;
            }
            if (wake)
            {
                ready_.notify_one();
            }
        }
        catch (...)
        {
            dropped.fetch_add(1, relaxed);
        }
    }

    ~access_log()
    {
        if (thread_.joinable())
        {
            {
                std::scoped_lock lock(mutex_);
                closed_ = true;
            }
            ready_.notify_one();
            thread_.join();
            if (dropped || failed)
            {
                std::cerr << "access_log dropped=" << dropped.load() << " write_failures=" << failed.load() << '\n';
            }
        }
    }
};

struct alignas(64) totals
{
    // Record a single bucket per request. Only a scrape needs cumulative counts.
    static constexpr std::array<std::uint64_t, 10>
        limits{100, 250, 500, 1000, 2500, 5000, 10000, 100000, 1000000, 10000000};
    std::array<counter, limits.size() + 1> latency{};
    std::array<counter, 6> statuses{};
    counter active{}, duration{}, reused{}, hits{}, aborted{};
    std::shared_ptr<pace::gateway::pool_counts> pool;

    void finish(unsigned status, std::uint64_t elapsed, bool reuse, bool cached, bool failed)
    {
        statuses[status < 600 ? status / 100 : 0].fetch_add(1, relaxed);
        duration.fetch_add(elapsed, relaxed);
        const auto bucket = std::lower_bound(limits.begin(), limits.end(), elapsed) - limits.begin();
        latency[bucket].fetch_add(1, relaxed);
        if (reuse)
        {
            reused.fetch_add(1, relaxed);
        }
        if (cached)
        {
            hits.fetch_add(1, relaxed);
        }
        if (failed)
        {
            aborted.fetch_add(1, relaxed);
        }
        active.fetch_sub(1, relaxed);
    }

    void append(std::string& out, const std::string& labels, bool upstream) const
    {
        const std::string prefix = upstream ? "paced_upstream_" : "paced_";
        for (std::size_t i = 0; i < statuses.size(); ++i)
        {
            out.append(prefix).append("requests_total{").append(labels).append(",status=\"");
            out += i ? std::to_string(i) + "xx" : "unknown";
            out += "\"} ";
            append_number(out, statuses[i].load(relaxed));
            out += '\n';
        }
        auto add = [&](const std::string& name, const counter& value)
        { out += prefix + name + "{" + labels + "} " + std::to_string(value.load(relaxed)) + "\n"; };
        add("requests_active", active);
        if (upstream)
        {
            add("reuses_total", reused);
            add("connections_open", pool->open);
            add("connections_idle", pool->idle);
            add("connections_created_total", pool->created);
        }
        else
        {
            add("cache_hits_total", hits);
        }
        const auto histogram = prefix + "request_duration_seconds";
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < latency.size(); ++i)
        {
            cumulative += latency[i].load(relaxed);
            const auto upper = i < limits.size() ? std::to_string(static_cast<double>(limits[i]) / 1e6) : "+Inf";
            out.append(histogram).append("_bucket{").append(labels).append(",le=\"").append(upper).append("\"} ");
            append_number(out, cumulative);
            out += '\n';
        }
        out += histogram + "_count{" + labels + "} " + std::to_string(cumulative) + "\n";
        out += histogram + "_sum{" + labels + "} " + std::to_string(static_cast<double>(duration.load(relaxed)) / 1e6)
               + "\n";
        add("aborted_total", aborted);
    }
};

struct site_metrics
{
    explicit site_metrics(std::string label)
        : name(std::move(label))
    {
    }

    std::string name;
    totals requests;
    std::map<std::string, std::vector<totals>, std::less<>> proxies;
};

struct registry final : pace::gateway::observer
{
    std::deque<site_metrics> sites;
    std::unique_ptr<pace::gateway::request_observer> start(std::size_t site, const http::request& req) override;
    std::unique_ptr<access_log> log;

    http::response metrics() const
    {
        std::string out = "paced_tcp_connections_active " + std::to_string(connections.active.load(relaxed))
                          + "\npaced_tcp_connections_total " + std::to_string(connections.accepted.load(relaxed))
                          + "\npaced_tcp_connections_rejected_total "
                          + std::to_string(connections.rejected.load(relaxed)) + "\n";
        auto add = [&](std::string_view name, const counter& value)
        {
            out += name;
            out += " " + std::to_string(value.load(relaxed)) + "\n";
        };
        out += "paced_build_info{crypto=\"" + std::string(crypto_backend()) + "\"} 1\n";
        add("paced_quic_connections_active", connections.quic_active);
        add("paced_quic_connections_total", connections.quic_accepted);
        add("paced_quic_accept_errors_total", connections.quic_accept_errors);
        add("paced_tls_handshake_failures_total", connections.tls_failures);
        add("paced_protocol_errors_total{protocol=\"http1\"}", connections.http1_errors);
        add("paced_protocol_errors_total{protocol=\"http2\"}", connections.http2_errors);
        add("paced_protocol_errors_total{protocol=\"http3\"}", connections.http3_errors);
        out += "# TYPE paced_request_duration_seconds histogram\n"
               "# TYPE paced_upstream_request_duration_seconds histogram\n";
        for (const auto& site : sites)
        {
            const auto label = "site=" + quoted_json(site.name, true);
            site.requests.append(out, label, false);
            for (const auto& [prefix, peers] : site.proxies)
            {
                for (std::size_t i = 0; i < peers.size(); ++i)
                {
                    peers[i].append(
                        out,
                        label + ",prefix=" + quoted_json(prefix, true) + ",upstream=\"" + std::to_string(i + 1) + "\"",
                        true
                    );
                }
            }
        }
        out += "paced_access_log_dropped_total " + std::to_string(log ? log->dropped.load() : 0) + "\n";
        out += "paced_access_log_write_failures_total " + std::to_string(log ? log->failed.load() : 0) + "\n";
        return {.body = std::move(out), .content_type = "text/plain; version=0.0.4; charset=utf-8"};
    }
};

struct observation final : pace::gateway::request_observer
{
    site_metrics& site;
    access_log* log;
    steady_clock::time_point start = steady_clock::now();
    totals* upstream = nullptr;
    entry row;

    observation(site_metrics& owner, access_log* output, const http::request& req)
        : site(owner)
        , log(output)
    {
        if (log)
        {
            if (log->client_ip && req.connection && req.connection->peer)
            {
                row.peer = req.connection->peer->address;
            }
            row.site = site.name;
            row.method = req.method.substr(0, 32);
            row.version = req.version;
            row.path = req.target.substr(0, std::min<std::size_t>(req.target.find_first_of("?#"), 2048));
        }
        site.requests.active.fetch_add(1, relaxed);
    }

    std::shared_ptr<pace::gateway::pool_counts> selected(std::string_view prefix, std::size_t index) noexcept override
    {
        if (upstream)
        {
            upstream->active.fetch_sub(1, relaxed);
            upstream = nullptr;
        }
        const auto route = site.proxies.find(prefix);
        if (route != site.proxies.end() && index < route->second.size())
        {
            upstream = &route->second[index];
            upstream->active.fetch_add(1, relaxed);
            row.upstream = index + 1;
            if (log)
            {
                row.prefix = route->first;
            }
            return upstream->pool;
        }
        return {};
    }

    void finish_http1(pace::gateway::request_outcome outcome, pace::gateway::http1_transfer transfer) noexcept override
    {
        row.transfer = transfer;
        finish(outcome);
    }

    void finish(pace::gateway::request_outcome outcome) noexcept override
    {
        row.status = outcome.status;
        row.duration = duration_cast<microseconds>(steady_clock::now() - start).count();
        site.requests.finish(row.status, row.duration, false, outcome.cache_hit, outcome.aborted);
        if (upstream)
        {
            upstream->finish(row.status, row.duration, outcome.reused, false, outcome.aborted);
        }
        if (log)
        {
            row.timestamp = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
            row.aborted = outcome.aborted;
            row.reused = outcome.reused;
            row.hit = outcome.cache_hit;
            log->submit(std::move(row));
        }
    }
};

std::unique_ptr<pace::gateway::request_observer> registry::start(std::size_t site, const http::request& req)
{
    return std::make_unique<observation>(sites.at(site), log.get(), req);
}
} // namespace

struct monitor::state
{
    settings options;
    std::shared_ptr<registry> data = std::make_shared<registry>();
    std::unique_ptr<pace::io_context> io;
    std::thread thread;

    ~state()
    {
        if (thread.joinable())
        {
            io->stop();
            thread.join();
        }
    }
};

monitor::monitor() = default;
monitor::~monitor() = default;

void monitor::configure(http::app& server, settings options)
{
    state_ = std::make_unique<state>();
    state_->options = std::move(options);
    site("_default");
    server.observe(state_->data);
}

void monitor::site(const std::string& name)
{
    if (state_)
    {
        state_->data->sites.emplace_back(name);
    }
}

void monitor::proxy(std::string prefix, std::size_t upstreams)
{
    if (!state_)
    {
        return;
    }
    while (prefix.size() > 1 && prefix.back() == '/')
    {
        prefix.pop_back();
    }
    auto [route, inserted] = state_->data->sites.back().proxies.try_emplace(std::move(prefix), upstreams);
    if (inserted)
    {
        for (auto& peer : route->second)
        {
            peer.pool = std::make_shared<pace::gateway::pool_counts>();
        }
    }
}

void monitor::start()
{
    if (!state_)
    {
        return;
    }
    auto& s = *state_;
    if (!s.options.access_log.empty())
    {
        s.data->log = std::make_unique<access_log>();
        s.data->log->start(s.options);
    }
    if (!s.options.listen)
    {
        return;
    }
    s.io = std::make_unique<pace::io_context>();
    http::app admin;
    http::listen_options options;
    options.max_connections = 32;
    options.http1.bounds.max_body_bytes = 0;
    admin.listen(*s.options.listen, options);
    admin.get("/healthz", [] { return http::text("ok\n"); });
    admin.get("/metrics", [&s] { return s.data->metrics(); });
    auto bound = std::make_shared<std::promise<void>>();
    auto ready = bound->get_future();
    http::serve_options serve;
    serve.on_listening = [bound](auto) { bound->set_value(); };
    s.io->spawn(admin.serve(std::move(serve)));
    s.thread = std::thread(
        [&s, bound]
        {
            try
            {
                s.io->run();
            }
            catch (...)
            {
                try
                {
                    bound->set_exception(std::current_exception());
                }
                catch (const std::future_error&)
                {
                    std::cerr << "metrics listener failed\n";
                }
            }
        }
    );
    ready.get();
}
} // namespace paced
