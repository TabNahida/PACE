"""Match the current stream receipt protocol in the v0.6.1 test peer."""

from pathlib import Path

path = Path("tests/quic_tests.cpp")
source = path.read_text()
source = source.replace("pace::task<void> interop_server(", """pace::task<void> read_receipt(pace::quic::stream& stream) {
    std::array<char, 2> payload{};
    auto remaining = std::span(payload).subspan(0);
    while (!remaining.empty()) {
        const auto size = co_await stream.read_some(remaining);
        require(size != 0, "missing cross-backend receipt");
        remaining = remaining.subspan(size);
    }
    require(std::string_view(payload.data(), payload.size()) == "ok", "bad cross-backend receipt");
}
pace::task<void> interop_server(""")
source = source.replace("""    co_await stream.write_all(message); stream.finish_write();
    while (stream.pending_write_bytes()) co_await stream.wait_events();
    listener.context().stop();""", """    co_await stream.write_all(message); stream.finish_write();
    auto receipt = co_await connection.accept_stream();
    co_await read_receipt(receipt);
    co_await receipt.write_all("ok");
    while (receipt.pending_write_bytes()) co_await receipt.wait_events();
    listener.context().stop();""")
source = source.replace("""    require(co_await read_to_end(stream) == message, "cross-backend response mismatch");
    // Allow the delayed""", """    require(co_await read_to_end(stream) == message, "cross-backend response mismatch");
    auto receipt = co_await connection.open_stream();
    co_await receipt.write_all("ok");
    co_await read_receipt(receipt);
    // Allow the delayed""")
path.write_text(source)
