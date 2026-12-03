#pragma once

#include <memory>

namespace pace::crypto
{
template <typename State, typename Update>
void update_context(std::unique_ptr<State>& state, Update update)
{
    try
    {
        update(*state);
    }
    catch (...)
    {
        state.reset();
        throw;
    }
}
} // namespace pace::crypto
