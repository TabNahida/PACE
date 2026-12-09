#include <pace/http/app.hpp>

int main()
{
    pace::http::app origin;
    origin.get("/hello", [] { return pace::http::text("hello from the API\n"); });
    origin.listen({"127.0.0.1", 9000});
    origin.run();
}
