#include <pace/runtime/io_context.hpp>

#include <iostream>

int main()
{
    pace::io_context io(pace::io_backend::automatic, pace::resource_profile::balanced);
    io.post(
        [&]
        {
            std::cout << pace::to_string(io.profile()) << '\n';
            io.stop();
        }
    );
    io.run();
}
