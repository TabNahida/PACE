#include <pace/http1.hpp>

#include <iostream>

int main()
{
    try
    {
        pace::http1::app app;
        app.get("/health", [] { return pace::http::text("ok\n"); });
        app.post("/echo", [](pace::http::request request) { return pace::http::text(std::move(request.body)); });
        std::cout << "Listening on http://127.0.0.1:8080\n";
        app.run(8080);
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
