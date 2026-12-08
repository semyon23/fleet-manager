#include "MissionAssigner.hpp"
#include "ReadyMissionSelection.hpp"

#include <algorithm>
#include <boost/asio/as_tuple.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/experimental/awaitable_operators.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <spdlog/spdlog.h>

using namespace boost::asio::experimental::awaitable_operators;

namespace {

constexpr auto kSafetyPeriod = std::chrono::seconds(5);
constexpr double kInf = std::numeric_limits<double>::infinity();

void fail_no_route(MissionStore& missions, Mission& mission, const std::string& message) {
    mission.state = "FAILED";
    mission.finished_at_ms = now_ms();
    mission.error = MissionError{"NO_ROUTE", message};
    for (auto& step : mission.step_states) {
        step.state = "CANCELED";
    }
    spdlog::warn("[assigner] mission {} failed: {}", mission.id, message);
    missions.changed(mission);   // завершённая уходит из памяти: mission дальше не трогаем
}

}  // namespace

MissionAssigner::MissionAssigner(asio::io_context& io_context, MissionStore& missions, AvailabilityTracker& availability,
                MapStore& maps, MissionRunner& runner)
    : io_context_(io_context),
      missions_(missions),
      availability_(availability),
      maps_(maps),
      runner_(runner),
      wakeup_(io_context, 1),
      timer_(io_context) {}

void MissionAssigner::start() {
    asio::co_spawn(io_context_, loop(), [](std::exception_ptr error) {
        if (!error) return;
        try {
            std::rethrow_exception(error);
        } catch (const std::exception& e) {
            spdlog::error("[assigner] coroutine failed: {}", e.what());
        }
    });
}

void MissionAssigner::stop() {
    stopped_ = true;
    wakeup_.close();
    timer_.cancel();
}

void MissionAssigner::wake() {
    wakeup_.try_send(boost::system::error_code{});
}

asio::awaitable<void> MissionAssigner::loop() {
    while (!stopped_) {
        timer_.expires_after(kSafetyPeriod);
        // Что раньше: сигнал «что-то изменилось» или 5 с. Вторую операцию || отменяет сам
        co_await (wakeup_.async_receive(asio::as_tuple(asio::use_awaitable)) ||
                  timer_.async_wait(asio::as_tuple(asio::use_awaitable)));
        if (!stopped_) {
            assign();
        }
    }
}


void MissionAssigner::assign() {
    const bool scoped = !runner_.traffic_ready();
    if (!maps_.loaded() || !missions_.loaded() || (scoped && !runner_.recovery_assignment_ready())) {
        return;
    }
    std::erase_if(overtaken_ready_, [this](const std::string& id) {
        const auto* mission = missions_.find(id);
        return !mission || mission->state != "QUEUED";
    });
    auto queue = missions_.queue();
    if (queue.empty()) return;

    const auto busy = missions_.busy_robots();
    std::vector<AvailabilityTracker::IdleRobot> free;
    for (auto& robot : availability_.idle_robots()) {
        if (!busy.contains(robot.robot_id)) {
            free.push_back(std::move(robot));
        }
    }
    std::vector<MissionRunner::SoonFree> soon;
    if (!scoped) soon = runner_.soon_free();

    struct Candidate {
        std::size_t robot_index;
        std::optional<double> seconds = std::nullopt;
        std::optional<routing::Route> route = std::nullopt;
        double nominal_seconds = 0;
        bool after_current = false;
        bool clear = false;
    };

    std::map<std::string, traffic::AssignmentTraffic> traffic_by_map;
    for (auto cursor = queue.begin(); cursor != queue.end(); ++cursor) {
        if (free.empty() && soon.empty()) break;
        auto& oldest = **cursor;
        if (scoped && !MissionRunner::recovery_move(oldest)) continue;

        const auto* graph = maps_.find(oldest.map_id);
        if (!graph) {
            fail_no_route(missions_, oldest, "map " + oldest.map_id + " no longer exists");
            continue;
        }
        if (oldest.steps.empty()) {
            fail_no_route(missions_, oldest, "mission has no steps");
            continue;
        }
        if (!graph->find_node(oldest.steps.front().node_id)) {
            fail_no_route(missions_, oldest,
                "node " + oldest.steps.front().node_id + " is no longer on map " + oldest.map_id);
            continue;
        }
        auto& router = *maps_.router(oldest.map_id);

        // Один снимок на карту. Примеряем задачи, пока ни один робот ещё
        // не закреплён за этим выбором. ETA победителя ограничивает поиск.
        const auto evaluate = [&](const Mission& mission, double limit, bool clear_only) -> std::optional<Candidate> {
            if (mission.steps.empty()) return {};
            const auto first = graph->find_node(mission.steps.front().node_id);
            if (!first) return {};
            const auto targets = graph->arrival_nodes(*first);
            const auto suits = [&](const auto& robot) {
                return robot.map_id == mission.map_id &&
                    (mission.requested_robot_id.empty() || robot.robot_id == mission.requested_robot_id);
            };

            std::vector<std::size_t> free_candidates;
            std::vector<std::uint32_t> free_nodes;
            for (std::size_t i = 0; i < free.size(); ++i) {
                if (!suits(free[i])) continue;
                if (const auto node = graph->find_node(free[i].last_node_id)) {
                    free_candidates.push_back(i);
                    free_nodes.push_back(*node);
                }
            }

            std::optional<Candidate> best;
            std::optional<Candidate> waiting;
            double best_time = limit;
            if (!free_nodes.empty()) {
                const auto nominal = router.times_to(targets, free_nodes, free_nodes.size(), limit);
                std::vector<std::pair<double, std::size_t>> ranked;
                for (std::size_t i = 0; i < nominal.size(); ++i) {
                    if (nominal[i] < limit) ranked.emplace_back(nominal[i], i);
                }
                std::ranges::sort(ranked);

                traffic::AssignmentTraffic* traffic = nullptr;
                if (!scoped && !ranked.empty()) {
                    auto snapshot = traffic_by_map.find(mission.map_id);
                    if (snapshot == traffic_by_map.end()) {
                        snapshot = traffic_by_map.emplace(mission.map_id, runner_.assignment_traffic(*graph)).first;
                    }
                    traffic = &snapshot->second;
                }

                for (const auto& [lower_bound, i] : ranked) {
                    if (lower_bound >= best_time) break;
                    const auto index = free_candidates[i];
                    const auto& robot = free[index].robot_id;
                    if (scoped) {
                        if (!runner_.assess_route(mission.id, robot).route.granted) continue;
                        return Candidate{.robot_index = index, .seconds = lower_bound};
                    }

                    if (!mission.requested_robot_id.empty()) {
                        auto path = traffic->route(router, robot, free_nodes[i], targets);
                        if (!path) continue;
                        best_time = path->seconds;
                        best = Candidate{.robot_index = index, .seconds = best_time,
                                         .route = std::move(path), .nominal_seconds = lower_bound};
                        break;
                    }

                    auto choice = traffic->assess(router, robot, free_nodes[i], targets, clear_only);
                    if (!choice) continue;
                    if (!choice->seconds) {
                        // Неизвестный срок оставляем запасным вариантом для старшей задачи.
                        if (limit == kInf && (!waiting || choice->route.seconds < waiting->route->seconds)) {
                            waiting = Candidate{.robot_index = index, .route = std::move(choice->route),
                                                .nominal_seconds = lower_bound};
                        }
                        continue;
                    }
                    if (*choice->seconds >= best_time) continue;
                    best_time = *choice->seconds;
                    best = Candidate{.robot_index = index, .seconds = best_time,
                                     .route = std::move(choice->route), .nominal_seconds = lower_bound,
                                     .clear = choice->clear};
                }
            }

            if (clear_only) return best;
            std::vector<std::size_t> soon_candidates;
            std::vector<std::uint32_t> soon_nodes;
            for (std::size_t i = 0; i < soon.size(); ++i) {
                if (!suits(soon[i])) continue;
                if (const auto node = graph->find_node(soon[i].end_node)) {
                    soon_candidates.push_back(i);
                    soon_nodes.push_back(*node);
                }
            }
            if (!soon_nodes.empty()) {
                const auto times = router.times_to(targets, soon_nodes, soon_nodes.size(), best_time);
                for (std::size_t i = 0; i < times.size(); ++i) {
                    const auto index = soon_candidates[i];
                    const auto total = times[i] + soon[index].remaining_seconds;
                    if (total >= best_time) continue;
                    best_time = total;
                    best = Candidate{.robot_index = index, .seconds = total, .after_current = true};
                }
            }
            if (best) return best;
            return waiting;
        };

        std::span<Mission* const> remaining(cursor, queue.end());
        if (scoped || free.empty()) remaining = remaining.first(1);
        const bool protect_oldest = overtaken_ready_.contains(oldest.id);
        auto [offset, candidate, counted_overtake] =
            assignment::select_ready_mission(remaining, protect_oldest, evaluate);
        if (!candidate) continue;

        if (offset > 0) {
            const auto selected = cursor + static_cast<std::ptrdiff_t>(offset);
            spdlog::info("[assigner] mission {} chosen before {} (same priority, {:.1f} s to the first step, counted overtake={})",
                         (*selected)->id, oldest.id, *candidate->seconds, counted_overtake);
            if (counted_overtake) overtaken_ready_.insert(oldest.id);
            // Убираем из очереди выбора только победителя, остальные остаются
            // в прежнем порядке и оцениваются заново для оставшихся роботов.
            std::rotate(cursor, selected, selected + 1);
        } else if (protect_oldest && candidate->clear) {
            spdlog::info("[assigner] mission {} gets priority after an overtake with a clear approach", oldest.id);
        }

        auto& mission = **cursor;
        overtaken_ready_.erase(mission.id);
        mission.state = "ASSIGNED";
        mission.assigned_at_ms = now_ms();
        const auto index = static_cast<std::ptrdiff_t>(candidate->robot_index);
        if (candidate->after_current) {
            const auto& robot = soon[candidate->robot_index];
            const double remaining_seconds = robot.remaining_seconds;
            mission.robot_id = robot.robot_id;
            const auto reason = std::format("after its current mission, {:.1f} s to the first step", *candidate->seconds);
            spdlog::info("[assigner] mission {} → robot {} ({})", mission.id, mission.robot_id, reason);
            soon.erase(soon.begin() + index);
            missions_.changed(mission, reason);
            runner_.set_next(mission, remaining_seconds);
            continue;
        }

        const auto& robot = free[candidate->robot_index];
        const auto start_node = robot.last_node_id;
        mission.robot_id = robot.robot_id;
        free.erase(free.begin() + index);
        const auto reason = candidate->seconds ? std::format("{:.1f} s to the first step", *candidate->seconds)
                                               : std::string("traffic wait is unknown");
        spdlog::info("[assigner] mission {} → robot {} ({})", mission.id, mission.robot_id, reason);
        missions_.changed(mission, reason);
        std::optional<MissionRunner::InitialRoute> initial;
        if (candidate->route) {
            // Следующее назначение увидит зависимость от выбранного маршрута.
            auto& path = *candidate->route;
            traffic_by_map.at(mission.map_id).note_intent(mission.robot_id, path, 1);
            const bool detour = path.seconds > candidate->nominal_seconds + 0.001;
            initial.emplace(MissionRunner::InitialRoute{graph->version, std::move(path), detour});
        }
        runner_.start_mission(mission, start_node, scoped, std::move(initial));
        if (scoped) return;
    }
}
