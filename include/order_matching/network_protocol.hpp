#pragma once

#include <cstdint>
#include <type_traits>

#include "order_matching/engine_loop.hpp"

namespace order_matching {

enum class WireMessageType : std::uint8_t {
    submit = 0,
    cancel = 1,
    shutdown = 2,
};

// Fixed 32-byte host-endian frame for the hot path TCP gateway.
struct alignas(8) BinaryOrderMessage {
    WireMessageType type{WireMessageType::submit};
    Side side{Side::buy};
    OrderType order_type{OrderType::limit};
    std::uint8_t flags{0};
    std::uint32_t instrument_id{0};
    std::uint64_t order_id{0};
    std::uint64_t price_ticks{0};
    std::uint32_t quantity{0};
    std::uint32_t reserved{0};
};

static_assert(std::is_trivially_copyable_v<BinaryOrderMessage>, "Wire messages must stay trivially copyable.");
static_assert(sizeof(BinaryOrderMessage) == 32, "Binary order messages must remain 32 bytes.");

[[nodiscard]] inline bool decode_binary_order_message(
    const BinaryOrderMessage& message,
    EngineCommand& command
) noexcept {
    switch (message.type) {
        case WireMessageType::submit:
            if (message.side != Side::buy && message.side != Side::sell) {
                return false;
            }

            if (message.order_type != OrderType::limit && message.order_type != OrderType::market) {
                return false;
            }

            command = EngineCommand::make_submit(SubmitOrderRequest{
                .order_id = message.order_id,
                .instrument_id = message.instrument_id,
                .price_ticks = message.price_ticks,
                .quantity = static_cast<Quantity>(message.quantity),
                .timestamp_ns = 0U,
                .side = message.side,
                .type = message.order_type,
            });
            return true;
        case WireMessageType::cancel:
            command = EngineCommand::make_cancel(message.order_id);
            return true;
        case WireMessageType::shutdown:
            command = EngineCommand::make_shutdown();
            return true;
    }

    return false;
}

}  // namespace order_matching
