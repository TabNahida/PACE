#include <pace/http1.hpp>

int main()
{
    pace::http1::app origin;
    origin.get("/hello", [] { return pace::http::text("hello from the API\n"); });
    origin.run(9000);
}
