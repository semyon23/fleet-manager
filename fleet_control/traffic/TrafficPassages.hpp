#pragma once

#include <algorithm>
#include <array>
#include <map>
#include <string_view>
#include <utility>

namespace traffic {

// Снимок потребностей в проезде. Строки принадлежат планам текущего прохода.
class TrafficPassages {
public:
    enum class Part { UnreleasedTail, Retained };

    void add(std::string_view map, std::string_view node, std::string_view robot, Part part) {
        auto& claims = claims_[{map, node}];
        if (claims.has_third_robot) return;

        for (auto& owner : claims.owners) {
            if (owner.robot.empty() || owner.robot == robot) {
                owner.robot = robot;
                owner.retained |= part == Part::Retained;
                return;
            }
        }
        claims.has_third_robot = true;
    }

    bool can_wait(std::string_view map, std::string_view node, std::string_view robot,
                  std::string_view replaced_tail_of = {}) const {
        const auto found = claims_.find({map, node});
        if (found == claims_.end()) return true;

        const auto& claims = found->second;
        if (claims.has_third_robot) return false;
        return std::ranges::all_of(claims.owners, [&](const auto& owner) {
            return owner.robot.empty() || owner.robot == robot ||
                (owner.robot == replaced_tail_of && !owner.retained);
        });
    }

private:
    struct Owner {
        std::string_view robot;
        bool retained = false;
    };

    struct Claims {
        // Проверка может исключить самого робота и один заменяемый хвост.
        // При трёх владельцах всегда останется чужая заявка на этот узел.
        std::array<Owner, 2> owners{};
        bool has_third_robot = false;
    };

    using Key = std::pair<std::string_view, std::string_view>;
    std::map<Key, Claims> claims_;
};

} // namespace traffic
