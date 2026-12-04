#include <pace/http1.hpp>

int main()
{
    pace::http1::app app;
    app.mount("/", "./public");
    app.run(8080);
}
