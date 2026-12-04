#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string_view>
#include <utility>

namespace traffic {

// Заявки на узлы в одном проходе планировщика. Идентификатор кандидата —
// позиция в отсортированном списке. Идентификаторы карты и узлов живут до конца прохода.
class IntersectionRequests {
public:
    void add(std::string_view map, std::string_view node, std::size_t candidate) {
        requests_.emplace(Key{map, node}, candidate);
    }

    // Для трёх и более заявок на этот узел сохраняем штатную очерёдность.
    // is_waiting исключает заявки, уже получившие локальный резерв.
    std::optional<std::size_t> sole_peer(std::string_view map, std::string_view node,
                                         std::size_t self, const auto& is_waiting) const {
        std::optional<std::size_t> peer;
        const auto [begin, end] = requests_.equal_range(Key{map, node});
        for (auto it = begin; it != end; ++it) {
            const auto candidate = it->second;
            if (candidate == self || !is_waiting(candidate)) continue;
            if (peer && *peer != candidate) return std::nullopt;
            peer = candidate;
        }
        return peer;
    }

private:
    using Key = std::pair<std::string_view, std::string_view>;
    std::multimap<Key, std::size_t> requests_;
};

} // namespace traffic
