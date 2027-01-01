#pragma once

namespace pace::quic::detail
{
// Keep end signals together for drivers scanning streams after input FIN.
// A local send reset also sets send_reset. An active row still needs the
// exact peer codes from the stream buffer.
struct stream_end_flags
{
    bool fin_acked : 1 = false;
    bool send_reset : 1 = false;
    bool receive_reset : 1 = false;
};
} // namespace pace::quic::detail
