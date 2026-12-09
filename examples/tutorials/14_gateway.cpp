#include <pace/http/app.hpp>

int main()
{
    pace::http::app app;
    app.mount("/", "./public");
    app.listen({"127.0.0.1", 8080});
    app.run();
}
