#include "MissionAssigner.hpp"
#include "ReadyMissionPair.hpp"
#include "ReadyMissionSelection.hpp"
#include "missions/WorkPoint.hpp"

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
    std::optional<Clock::time_point> pair_deadline;
    while (!stopped_) {
        timer_.expires_at(pair_deadline.value_or(Clock::now() + kSafetyPeriod));
        // Событие может собрать пару раньше срока, а страховочный проход остаётся.
        co_await (wakeup_.async_receive(asio::as_tuple(asio::use_awaitable)) ||
                  timer_.async_wait(asio::as_tuple(asio::use_awaitable)));
        if (!stopped_) {
            if (auto departure = runner_.point_departure()) {
                const auto status = co_await missions_.create(std::move(*departure));
                if (!status.ok()) spdlog::warn("[assigner] cannot queue departure: {}", status.error_message());
            }
        }
        if (!stopped_) {
            pair_deadline = assign();
        }
    }
}


auto MissionAssigner::assign() -> std::optional<Clock::time_point> {
    const bool scoped = !runner_.traffic_ready();
    if (!maps_.loaded() || !missions_.loaded() || (scoped && !runner_.recovery_assignment_ready())) {
        return std::nullopt;
    }
    std::erase_if(overtaken_ready_, [this](const std::string& id) {
        const auto* mission = missions_.find(id);
        return !mission || mission->state != "QUEUED";
    });
    auto queue = missions_.queue();

    const auto now = Clock::now();
    const auto busy = missions_.busy_robots();
    std::vector<AvailabilityTracker::IdleRobot> free;
    auto idle = availability_.idle_robots();
    free.reserve(idle.size());
    decltype(free_since_) observed;
    observed.reserve(idle.size());
    for (auto& robot : idle) {
        if (busy.contains(robot.robot_id)) continue;
        auto previous = free_since_.extract(robot.robot_id);
        if (previous.empty()) observed.emplace(robot.robot_id, now);
        else observed.insert(std::move(previous));
        free.push_back(std::move(robot));
    }
    free_since_.swap(observed);
    std::unordered_set<std::string> leaving;
    std::erase_if(queue, [&](Mission* mission) {
        if (mission->yield_from.empty()) return false;
        const auto free_robot = std::ranges::find(free, mission->requested_robot_id, &AvailabilityTracker::IdleRobot::robot_id);
        const bool start_changed = free_robot != free.end() &&
            (free_robot->map_id != mission->map_id || free_robot->last_node_id != mission->yield_from);
        const bool stale_transit = !scoped && mission->transit_yield && !runner_.transit_yield_current(*mission);
        if (start_changed || stale_transit) {
            // Служебная заявка ещё в очереди, а робот уже освободил её старт.
            mission->state = "CANCELED";
            mission->finished_at_ms = now_ms();
            mission->step_states.front().state = "CANCELED";
            missions_.changed(*mission, stale_transit ? "transit yield expired or parking requested" : "work point already clear");
            return true;
        }
        leaving.insert(mission->requested_robot_id);
        return false;
    });
    if (queue.empty()) return std::nullopt;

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
    const auto assign_idle = [&](Mission& mission, Candidate candidate, const Graph& graph) {
        overtaken_ready_.erase(mission.id);
        mission.state = "ASSIGNED";
        mission.assigned_at_ms = now_ms();
        const auto& robot = free[candidate.robot_index];
        const auto start_node = robot.last_node_id;
        mission.robot_id = robot.robot_id;
        free_since_.erase(robot.robot_id);
        free.erase(free.begin() + static_cast<std::ptrdiff_t>(candidate.robot_index));

        const auto reason = candidate.seconds ? std::format("{:.1f} s to the first step", *candidate.seconds)
                                             : std::string("traffic wait is unknown");
        spdlog::info("[assigner] mission {} → robot {} ({})", mission.id, mission.robot_id, reason);
        missions_.changed(mission, reason);
        std::optional<MissionRunner::InitialRoute> initial;
        if (candidate.route) {
            auto& path = *candidate.route;
            traffic_by_map.at(mission.map_id).note_intent(mission.robot_id, path, 1);
            const bool detour = path.seconds > candidate.nominal_seconds + 0.001;
            initial.emplace(MissionRunner::InitialRoute{graph.version, std::move(path), detour});
        }
        runner_.start_mission(mission, start_node, scoped, std::move(initial));
    };

    std::unordered_set<std::string> working_maps;
    if (!scoped && !free.empty() && queue.size() >= 2) {
        for (const auto* mission : missions_.active()) {
            if (mission->state == "RUNNING" && !mission->robot_id.empty()) working_maps.insert(mission->map_id);
        }
    }
    std::unordered_set<std::string> checked_maps;
    std::unordered_set<std::string> deferred_maps;
    std::optional<Clock::time_point> next_deadline;
    for (auto cursor = queue.begin(); cursor != queue.end(); ++cursor) {
        if (free.empty() && soon.empty()) break;
        auto& oldest = **cursor;
        if ((scoped && !MissionRunner::recovery_move(oldest)) || deferred_maps.contains(oldest.map_id)) continue;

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
        const auto evaluate = [&](const Mission& mission, double limit, bool clear_only,
                                  std::optional<std::size_t> only = std::nullopt) -> std::optional<Candidate> {
            if (mission.steps.empty()) return {};
            if (work_point::simple_move(mission) && !work_point::can_assign_move(mission, missions_.active())) return {};
            const auto first = graph->find_node(mission.steps.front().node_id);
            if (!first) return {};
            const auto targets = graph->arrival_nodes(*first);
            const auto suits = [&](const auto& robot) {
                return robot.map_id == mission.map_id &&
                    (!mission.yield_from.empty() || !leaving.contains(robot.robot_id)) &&
                    (mission.requested_robot_id.empty() || robot.robot_id == mission.requested_robot_id);
            };

            std::vector<std::size_t> free_candidates;
            std::vector<std::uint32_t> free_nodes;
            for (std::size_t i = 0; i < free.size(); ++i) {
                if (!suits(free[i])) continue;
                if (const auto node = graph->find_node(free[i].last_node_id);
                    node && runner_.work_point_assignment(mission, *graph, free[i].robot_id, *node)) {
                    // Свободный робот на цели обслужит первую заявку из этой очереди.
                    if (work_point::simple_move(mission) && std::ranges::find(targets, *node) != targets.end()) {
                        free_candidates.assign(1, i);
                        free_nodes.assign(1, *node);
                        break;
                    }
                    if (only && i != *only) continue;
                    free_candidates.push_back(i);
                    free_nodes.push_back(*node);
                }
            }
            if (only && !free_candidates.empty() && free_candidates.front() != *only) return {};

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
                        auto path = mission.transit_yield
                            ? runner_.transit_yield_route(mission, *graph, robot, free_nodes[i])
                            : traffic->route(router, robot, free_nodes[i], targets);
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

            if (clear_only || mission.transit_yield) return best;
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
        const auto cohort = assignment::ready_pair_cohort(remaining);
        if (!scoped && soon.empty() && checked_maps.insert(oldest.map_id).second && cohort.size() >= 2) {
            std::vector<std::size_t> on_map;
            for (std::size_t i = 0; i < free.size() && on_map.size() < 3; ++i) {
                if (free[i].map_id == oldest.map_id) on_map.push_back(i);
            }
            const auto open_approach = [&](const Mission& mission, std::size_t robot, double limit) {
                return evaluate(mission, limit, true, robot);
            };
            const auto protected_job = [&](const Mission& mission) {
                return overtaken_ready_.contains(mission.id);
            };

            if (on_map.size() == 1) {
                const auto deadline = assignment::ready_pair_deadline(
                    free_since_.at(free[on_map[0]].robot_id), Clock::now(), working_maps.contains(oldest.map_id));
                if (deadline && open_approach(oldest, on_map[0], kInf)) {
                    deferred_maps.insert(oldest.map_id);
                    next_deadline = next_deadline ? std::min(*next_deadline, *deadline) : *deadline;
                    continue;
                }
            } else if (on_map.size() == 2) {
                auto pair = assignment::select_ready_pair(cohort, {on_map[0], on_map[1]},
                                                          open_approach, protected_job);
                if (pair) {
                    const auto first_id = oldest.id;
                    auto second_robot = pair->second_robot;
                    if (pair->first.robot_index < second_robot) --second_robot;
                    assign_idle(oldest, std::move(pair->first), *graph);

                    // Сначала зафиксировали выбор старшей. Повторно проверяем
                    // вторую заявку с учётом уже записанного намерения первого.
                    const auto tail = cohort.subspan(1);
                    auto second = assignment::select_ready_partner(tail, second_robot, open_approach, protected_job);
                    if (second && 1 + second->offset == pair->second_offset) {
                        if (second->overtaken) overtaken_ready_.insert(tail[*second->overtaken]->id);
                        const auto selected = cursor + 1 + static_cast<std::ptrdiff_t>(second->offset);
                        spdlog::info("[assigner] joint assignment {} and {}", first_id, (*selected)->id);
                        assign_idle(**selected, std::move(second->candidate), *graph);
                        std::rotate(cursor + 1, selected, selected + 1);
                        ++cursor;
                    }
                    continue;
                }
            }
        }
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
        if (!candidate->after_current) {
            assign_idle(mission, std::move(*candidate), *graph);
            if (scoped) return std::nullopt;
            continue;
        }
        overtaken_ready_.erase(mission.id);
        mission.state = "ASSIGNED";
        mission.assigned_at_ms = now_ms();
        const auto index = static_cast<std::ptrdiff_t>(candidate->robot_index);
        const auto& robot = soon[candidate->robot_index];
        const double remaining_seconds = robot.remaining_seconds;
        mission.robot_id = robot.robot_id;
        const auto reason = std::format("after its current mission, {:.1f} s to the first step", *candidate->seconds);
        spdlog::info("[assigner] mission {} → robot {} ({})", mission.id, mission.robot_id, reason);
        soon.erase(soon.begin() + index);
        missions_.changed(mission, reason);
        runner_.set_next(mission, remaining_seconds);
    }
    return next_deadline;
}
