done = function(summary, latency, _)
    io.write(string.format("counts %d %d %d %d %d %d %d\n",
        summary.requests, summary.duration, summary.errors.connect, summary.errors.read,
        summary.errors.write, summary.errors.status, summary.errors.timeout))
    io.write(string.format("latency_us %.1f %.1f %.1f\n",
        latency:percentile(50), latency:percentile(95), latency:percentile(99)))
end
