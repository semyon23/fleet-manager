#pragma once

#include "traffic/DecisionRecord.hpp"
#include <set>
#include <sstream>
#include <spdlog/spdlog.h>

namespace traffic::replay {

// Один кадр на расчёт выбранной миссии. Запись синхронна на потоке control.
class DecisionCapture {
public:
    explicit DecisionCapture(const std::string& ids) {
        std::istringstream input(ids);
        for (std::string id; std::getline(input, id, ',');)
            if (!id.empty()) missions_.insert(std::move(id));
    }

    void begin(const std::string& mission, const Graph& graph, double speed, auto fill) {
        frame_.reset();
        if (!missions_.contains(mission)) return;
        frame_.emplace();
        observe([&](json& f) {
            if (!map_ || map_->first != graph.map_id || map_->second != graph.version) {
                spdlog::info("[traffic-replay-map] {}", map_record(graph, speed).dump());
                map_.emplace(graph.map_id, graph.version);
            }
            fill(f);
        });
    }

    void observe(auto fill) {
        if (!frame_) return;
        try {
            fill(*frame_);
        } catch (const std::exception& e) {
            // Ошибка диагностики не должна закрыть выдачу движения в traffic_loop.
            frame_.reset();
            missions_.clear();
            spdlog::warn("[traffic] decision recording disabled: {}", e.what());
        }
    }

    void finish(const Graph& graph, std::span<const std::uint32_t> nodes,
                const auto& opposing, const std::string& robot) {
        observe([&](json& f) {
            auto claims = json::array();
            for (std::size_t i = 0; i + 1 < nodes.size(); ++i) {
                const auto& from = graph.nodes.at(nodes[i]).id;
                const auto& to = graph.nodes.at(nodes[i + 1]).id;
                const auto [b, e] = opposing.equal_range({graph.map_id, to, from});
                for (auto it = b; it != e; ++it) {
                    const auto& c = it->second;
                    if (c.mission->robot_id == robot) continue;
                    claims.push_back({{"edge_index", i}, {"from", to}, {"to", from},
                        {"robot", c.mission->robot_id}, {"mission", c.mission->id}, {"step", c.step},
                        {"future", c.mission->current_step != static_cast<int>(c.step)}});
                }
            }
            f["opposing"] = std::move(claims);
            spdlog::info("[traffic-replay] {}", f.dump());
        });
        frame_.reset();
    }

private:
    std::set<std::string> missions_;
    std::optional<std::pair<std::string, std::uint32_t>> map_;
    std::optional<json> frame_;
};
} // namespace traffic::replay
