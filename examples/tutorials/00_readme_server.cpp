#include <pace/http1.hpp>

int main()
{
    pace::http1::app app;
    app.get("/hello", [] { return pace::http::text("Hello from PACE\n"); });
    app.run(8080);
}
