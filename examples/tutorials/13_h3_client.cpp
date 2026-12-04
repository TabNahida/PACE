#include <pace/http3.hpp>
#include <pace/runtime.hpp>

#include <iostream>

pace::task<pace::http::response> get_health()
{
    pace::tls::config trust;
    trust.trust = pace::crypto::trust_store::system_default()->with_roots_from_pem_file("tests/certs/ca.pem");
    trust.alpn = {"h3"};
    auto connection = co_await pace::quic::connect(trust, {"127.0.0.1", 9094}, "localhost");
    co_return co_await pace::http3::async_get(std::move(connection), "localhost:9094", "/health");
}

int main()
{
    try
    {
        auto reply = pace::run(get_health);
        std::cout << reply.status << " " << reply.body;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
