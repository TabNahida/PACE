#include <pace/http/app.hpp>

int main()
{
    pace::http::app app;
    app.get("/hello", [] { return pace::http::text("Hello from PACE\n"); });
    app.listen({"127.0.0.1", 8080});
    app.run();
}
