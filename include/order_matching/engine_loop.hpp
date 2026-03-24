#pragma once

#include <cstdint>
#include <type_traits>
#include <utility>

#include "order_matching/matching_engine.hpp"
#include "order_matching/spsc_queue.hpp"
#include "order_matching/timing.hpp"

namespace order_matching {

enum class EngineCommandType : std::uint8_t {
    submit = 0,
    cancel = 1,
    shutdown = 2,
};

struct EngineCommand {
    EngineCommandType type{EngineCommandType::submit};
    SubmitOrderRequest submit_request{};
    OrderId cancel_order_id{0};
    TimestampNs ingress_timestamp_ns{0};

    [[nodiscard]] static constexpr EngineCommand make_submit(
        const SubmitOrderRequest& request,
        TimestampNs ingress_timestamp_ns = 0U
    ) noexcept {
        return EngineCommand{
            .type = EngineCommandType::submit,
            .submit_request = request,
            .cancel_order_id = 0U,
            .ingress_timestamp_ns = ingress_timestamp_ns,
        };
    }

    [[nodiscard]] static constexpr EngineCommand make_cancel(
        OrderId order_id,
        TimestampNs ingress_timestamp_ns = 0U
    ) noexcept {
        return EngineCommand{
            .type = EngineCommandType::cancel,
            .submit_request = {},
            .cancel_order_id = order_id,
            .ingress_timestamp_ns = ingress_timestamp_ns,
        };
    }

    [[nodiscard]] static constexpr EngineCommand make_shutdown(
        TimestampNs ingress_timestamp_ns = 0U
    ) noexcept {
        return EngineCommand{
            .type = EngineCommandType::shutdown,
            .submit_request = {},
            .cancel_order_id = 0U,
            .ingress_timestamp_ns = ingress_timestamp_ns,
        };
    }
};

static_assert(std::is_trivially_copyable_v<EngineCommand>, "Engine commands must be trivially copyable.");

struct EngineCommandResult {
    EngineCommandType type{EngineCommandType::submit};
    OrderId order_id{0};
    SubmitOrderResult submit_result{};
    CancelOrderResult cancel_result{};
    TimestampNs ingress_timestamp_ns{0};
    TimestampNs engine_start_timestamp_ns{0};
    TimestampNs completion_timestamp_ns{0};

    [[nodiscard]] TimestampNs end_to_end_latency_ns() const noexcept {
        if (ingress_timestamp_ns == 0U || completion_timestamp_ns < ingress_timestamp_ns) {
            return 0U;
        }

        return completion_timestamp_ns - ingress_timestamp_ns;
    }

    [[nodiscard]] TimestampNs internal_latency_ns() const noexcept {
        if (completion_timestamp_ns < engine_start_timestamp_ns) {
            return 0U;
        }

        return completion_timestamp_ns - engine_start_timestamp_ns;
    }
};

static_assert(
    std::is_trivially_copyable_v<EngineCommandResult>,
    "Engine command results should remain trivially copyable."
);

template <std::size_t Capacity>
class Gateway {
public:
    explicit Gateway(SpscQueue<EngineCommand, Capacity>& command_queue) noexcept
        : command_queue_(command_queue) {}

    [[nodiscard]] bool try_submit(const SubmitOrderRequest& request) noexcept {
        return command_queue_.try_enqueue(EngineCommand::make_submit(request, current_time_ns()));
    }

    [[nodiscard]] bool try_cancel(OrderId order_id) noexcept {
        return command_queue_.try_enqueue(EngineCommand::make_cancel(order_id, current_time_ns()));
    }

    [[nodiscard]] bool try_shutdown() noexcept {
        return command_queue_.try_enqueue(EngineCommand::make_shutdown(current_time_ns()));
    }

private:
    SpscQueue<EngineCommand, Capacity>& command_queue_;
};

template <std::size_t Capacity>
class MatchingEngineLoop {
public:
    MatchingEngineLoop(
        MatchingEngine& engine,
        SpscQueue<EngineCommand, Capacity>& command_queue
    ) noexcept
        : engine_(engine),
          command_queue_(command_queue) {}

    template <typename TradeSink, typename ResultSink>
    void run(TradeSink&& trade_sink, ResultSink&& result_sink) {
        while (true) {
            if (!poll_once(trade_sink, result_sink)) {
                continue;
            }

            if (!running_) {
                break;
            }
        }
    }

    template <typename TradeSink, typename ResultSink>
    [[nodiscard]] bool poll_once(TradeSink&& trade_sink, ResultSink&& result_sink) {
        EngineCommand command{};
        if (!command_queue_.try_dequeue(command)) {
            return false;
        }

        const TimestampNs engine_start_timestamp_ns = current_time_ns();

        switch (command.type) {
            case EngineCommandType::submit: {
                const SubmitOrderResult submit_result = engine_.submit_order(
                    command.submit_request,
                    std::forward<TradeSink>(trade_sink)
                );
                const TimestampNs completion_timestamp_ns = current_time_ns();

                result_sink(EngineCommandResult{
                    .type = EngineCommandType::submit,
                    .order_id = command.submit_request.order_id,
                    .submit_result = submit_result,
                    .cancel_result = {},
                    .ingress_timestamp_ns = command.ingress_timestamp_ns,
                    .engine_start_timestamp_ns = engine_start_timestamp_ns,
                    .completion_timestamp_ns = completion_timestamp_ns,
                });
                break;
            }
            case EngineCommandType::cancel: {
                const CancelOrderResult cancel_result = engine_.cancel_order(command.cancel_order_id);
                const TimestampNs completion_timestamp_ns = current_time_ns();
                result_sink(EngineCommandResult{
                    .type = EngineCommandType::cancel,
                    .order_id = command.cancel_order_id,
                    .submit_result = {},
                    .cancel_result = cancel_result,
                    .ingress_timestamp_ns = command.ingress_timestamp_ns,
                    .engine_start_timestamp_ns = engine_start_timestamp_ns,
                    .completion_timestamp_ns = completion_timestamp_ns,
                });
                break;
            }
            case EngineCommandType::shutdown:
                running_ = false;
                break;
        }

        return true;
    }

private:
    MatchingEngine& engine_;
    SpscQueue<EngineCommand, Capacity>& command_queue_;
    bool running_{true};
};

}  // namespace order_matching
