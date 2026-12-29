#include <pace/http/app.hpp>

#include <iostream>
#include <memory>

int main()
{
    pace::http::app app;
    auto counters = std::make_shared<pace::gateway::observer>();
    app.observe(counters);
    auto& site = app.site({"localhost"});
    site.get("/healthz", [] { return pace::http::text("ok\n"); });
    site.mount("/files", "public");
    site.proxy("/api", "http://127.0.0.1:9001");
    app.listen({"127.0.0.1", 8080});
    app.run();
    std::cout << "Accepted connections: " << counters->connections.accepted.load() << '\n';
}
