#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace fms::v1 { class MoveStep; }
namespace fms::dispatch::v1 { class RouteTail; }

namespace fms::move_tail {

inline bool is_load_action(std::string_view type) {
    return type == "pick" || type == "drop";
}

inline std::string node_action_prefix(std::string_view order_id, int index) {
    return std::string(order_id) + "-n" + std::to_string(index);
}

inline std::string generated_action_id(const std::string& prefix, int ordinal) {
    return prefix + "-" + std::to_string(ordinal);
}

// Одна проверка и для отправки в dispatch, и для чтения журнала control.
// order_id первой попытки нужен для сохранения ID операции на конечном узле.
// При ошибке result остаётся прежним.
std::string rebuild(const v1::MoveStep& current, const dispatch::v1::RouteTail& tail,
                    std::uint32_t issued, std::uint32_t wanted, std::string_view order_id,
                    v1::MoveStep& result);

} // namespace fms::move_tail
