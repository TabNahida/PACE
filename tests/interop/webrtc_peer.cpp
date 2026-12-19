// Test-only signaling over pipes. Never connect to non-loopback candidates.
#include <pace/runtime/run.hpp>
#include <pace/webrtc.hpp>

#include <iostream>
#include <iterator>

int main()
{
    using namespace pace::webrtc;
    try
    {
        remote_session remote;
        remote.set_description(std::string(std::istreambuf_iterator<char>(std::cin), {}));
        if (remote.candidates().size() != 1 || remote.candidates()[0].address != "127.0.0.1")
        {
            return 2;
        }
        pace::run(
            [&](pace::io_context& io) -> pace::task<void>
            {
                pace::udp::socket socket(io, {"127.0.0.1", 0});
                const auto local = make_credentials();
                const auto& data = *remote.description();
                const auto role = data.setup == "actpass" ? ice_role::controlled : ice_role::controlling;
                const auto port = socket.local_endpoint().port;
                // SHA-256 of tests/certs/localhost.pem. This fixture only exercises signaling.
                data_description offer{
                    local,
                    data.mid,
                    "C3:68:4A:2F:2B:70:36:53:8C:59:84:64:18:52:CB:BA:CD:67:92:3D:0C:ED:6D:36:E1:CB:36:0B:19:35:D2:DD",
                    role == ice_role::controlling ? "actpass" : "active",
                    5000
                };
                const auto sdp = format_description(offer, socket.local_endpoint());
                std::cout << sdp << std::endl;
                const auto result =
                    co_await check_pair(socket, {"127.0.0.1", remote.candidates().front().port}, local, data.ice, role);
                if (result.port != port || result.address != "127.0.0.1")
                {
                    throw std::runtime_error("incorrect mapped address");
                }
            }
        );
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
