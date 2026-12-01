// import pace through the installed package: interface files of disabled modules must still scan.
#include <coroutine>
#include <iostream>
import pace;

pace::task<int> answer()
{
    co_await pace::yield();
    co_return 42;
}

int main()
{
    const int value = pace::run(answer);
    std::cout << "PACE package module consumer: " << value << '\n';
    return value == 42 ? 0 : 1;
}
