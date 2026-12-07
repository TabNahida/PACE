#include <App.h>

struct session
{
};

int main(int argc, char** argv)
{
    if (argc != 2)
    {
        return 1;
    }
    uWS::App app;
    app.ws<session>(
        "/*",
        {.compression = uWS::DISABLED,
         .message = [](auto* socket, std::string_view payload, uWS::OpCode type)
         { socket->send(payload, type, false); }}
    );
    app.listen(
        "127.0.0.1",
        std::stoi(argv[1]),
        [](auto* socket)
        {
            if (!socket)
            {
                throw std::runtime_error("listen failed");
            }
        }
    );
    app.run();
}
