#include "missions/ExecutionRecovery.hpp"
#include "missions/RecoveryAssessment.hpp"
#include "fleet/Availability.hpp"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>
#include <google/protobuf/util/message_differencer.h>

namespace execution_recovery {
namespace {
namespace db = fms::database::v1;
namespace dp = fms::dispatch::v1;
namespace fms1 = fms::v1;
using nlohmann::json;
using google::protobuf::util::MessageDifferencer;

bool snapshot_matches(const json& snapshot, std::uint32_t attempt, const Grant& grant) {
    const auto& base = snapshot.at("protectedBase");
    const auto& route = grant.base;
    return snapshot.at("version") == 1 && snapshot.at("attempt") == attempt &&
           snapshot.at("mapVersion") == route.version && base.at("robot") == route.robot &&
           base.at("key") == route.key && base.at("map") == route.map &&
           base.at("version") == route.version && base.at("nodes") == route.nodes &&
           base.at("edges") == route.edges && base.at("reached").is_number_unsigned() &&
           base.at("reached").get<std::uint64_t>() < route.nodes.size();
}

bool set_prefix(traffic::ProtectedRoute& route, const fms1::MoveStep& move, const Graph& graph,
                std::uint32_t count) {
    if (!count || count < route.nodes.size() || count > static_cast<unsigned>(move.nodes_size()))
        return false;
    for (auto i = route.nodes.size(); i < count; ++i) {
        const auto& n = move.nodes(static_cast<int>(i));
        const auto v = graph.find_node(n.node_id());
        if (!v || n.map_id() != graph.map_id || n.x() != graph.nodes[*v].x || n.y() != graph.nodes[*v].y)
            return false;
        if (i) {
            const auto& eid = move.edges(static_cast<int>(i - 1)).edge_id();
            const auto pos = graph.edge_index.find(eid);
            if (pos == graph.edge_index.end() || pos->second >= graph.edges.size()) return false;
            const auto& edge = graph.edges[pos->second];
            if (edge.id != eid || edge.from != route.nodes.back() || edge.to != *v) return false;
            route.edges.push_back(pos->second);
        }
        route.nodes.push_back(*v);
    }
    return true;
}

bool compatible_progress(const fms1::MoveProgress& p, const fms1::MoveStep& move,
                         const Grant& grant) {
    return p.total_nodes() == static_cast<unsigned>(move.nodes_size()) &&
           p.released_nodes() && p.released_nodes() <= grant.base.nodes.size() &&
           p.last_node_index() < p.released_nodes() &&
           p.last_node_id() == move.nodes(static_cast<int>(p.last_node_index())).node_id() &&
           p.confirmed_revision() <= p.revision() && p.revision() <= grant.revision;
}

bool replay_tail(fms1::MoveStep& move, const dp::RouteTail& tail, const Graph& graph,
                 std::size_t issued, std::size_t reached) {
    const auto total = static_cast<std::size_t>(move.nodes_size());
    if (issued >= total || tail.from_index() < issued - 1 || tail.from_index() >= total ||
        tail.nodes_size() != tail.edges_size() || reached != issued - 1) return false;

    const auto has_actions = [](const auto& item) { return !item.actions().empty(); };
    if (std::ranges::any_of(move.nodes(), has_actions) || std::ranges::any_of(move.edges(), has_actions))
        return false;
    for (const auto& node : tail.nodes()) {
        if (has_actions(node) || !std::isfinite(node.theta()) ||
            !std::isfinite(node.allowed_deviation_xy()) || node.allowed_deviation_xy() < 0 ||
            !std::isfinite(node.allowed_deviation_theta()) || node.allowed_deviation_theta() < 0)
            return false;
    }
    for (const auto& edge : tail.edges()) {
        if (has_actions(edge) || !std::isfinite(edge.orientation()) ||
            (edge.has_maximum_speed() && (!std::isfinite(edge.maximum_speed()) || edge.maximum_speed() <= 0)))
            return false;
    }

    // Узел стыка и выданные рёбра остаются на исходных индексах.
    const auto goal = move.nodes(move.nodes_size() - 1);
    const int anchor = static_cast<int>(tail.from_index());
    move.mutable_nodes()->DeleteSubrange(anchor + 1, move.nodes_size() - anchor - 1);
    move.mutable_edges()->DeleteSubrange(anchor, move.edges_size() - anchor);
    move.mutable_nodes()->MergeFrom(tail.nodes());
    move.mutable_edges()->MergeFrom(tail.edges());
    traffic::ProtectedRoute geometry;
    return MessageDifferencer::Equals(goal, move.nodes(move.nodes_size() - 1)) &&
           set_prefix(geometry, move, graph, move.nodes_size());
}

bool matches_route(const Authority& a, const fms1::Mission& effective, const fms1::MissionStatus& status) {
    auto expected = a.add.mission();
    if (effective.nodes_size() != expected.nodes_size() || status.steps_size() != expected.nodes_size() ||
        a.steps.size() != static_cast<std::size_t>(expected.nodes_size()))
        return false;
    for (int i = 0; i < expected.nodes_size(); ++i) {
        auto* node = expected.mutable_nodes(i);
        const auto& step = status.steps(i);
        const auto& grant = a.steps[i];
        const auto revision = step.move().revision();
        if (step.node_id() != node->id() || revision > grant.revision) return false;
        const auto released = grant.released_by_revision[revision];
        if (step.has_move() && step.move().released_nodes() != released) return false;

        // Dispatch может ещё видеть предыдущую ревизию. Сверяем именно её путь.
        const auto tail = grant.tails.upper_bound(revision);
        auto* move = node->mutable_move();
        if (tail != grant.tails.begin()) *move = std::prev(tail)->second;
        move->set_released_nodes(released);
    }
    return MessageDifferencer::Equals(effective, expected);
}
} // namespace

std::optional<Authority> read_authority(const Mission& mission, const Graph& graph,
                                       std::span<const Command> records, std::uint32_t attempt) {
    Authority a;
    if (mission.map_id != graph.map_id || mission.robot_id.empty()) return {};
    const Command* add = nullptr;
    const Command* cancel = nullptr;
    std::map<std::string, std::map<std::uint32_t, const Command*>> extensions;
    for (const auto& cmd : records) {
        if (cmd.mission_id() != mission.id || cmd.attempt() > attempt) return {};
        if (cmd.attempt() < attempt) {
            // A different Add can win this mission only after an earlier Add was refused.
            if (cmd.kind() != db::CONTROL_COMMAND_KIND_ADD_MISSION) return {};
            continue;
        }
        if (cmd.robot_id() != mission.robot_id || cmd.map_id() != graph.map_id ||
            cmd.map_version() != graph.version || cmd.recovery_version() != 1) return {};
        switch (cmd.kind()) {
        case db::CONTROL_COMMAND_KIND_ADD_MISSION:
            if (add) return {};
            add = &cmd;
            break;
        case db::CONTROL_COMMAND_KIND_EXTEND_MISSION:
            if (!extensions[cmd.move_node_id()].emplace(cmd.revision(), &cmd).second) return {};
            break;
        case db::CONTROL_COMMAND_KIND_CANCEL_MISSION: {
            dp::CancelMissionRequest req;
            if (cancel || !req.ParseFromString(cmd.request_proto()) || req.mission_id() != mission.id)
                return {};
            cancel = &cmd;
            break;
        }
        default: return {};
        }
    }
    if (!add || !a.add.ParseFromString(add->request_proto()) || a.add.attempt() != attempt) return {};
    const auto& original = a.add.mission();
    if (original.mission_id() != mission.id || original.robot_id() != mission.robot_id ||
        original.nodes_size() == 0 || original.nodes_size() != static_cast<int>(mission.steps.size()))
        return {};
    try {
        const auto saved = json::parse(add->recovery_json());
        const auto& original_doc = saved.at("mission");
        const auto current_doc = mission_json(mission);
        for (const auto* field : {"id", "robotId", "mapId", "name", "priority", "requestedRobotId", "steps", "createdAt"}) {
            if (original_doc.at(field) != current_doc.at(field)) return {};
        }
        const auto& paths = saved.at("routes");
        const auto& links = saved.at("edges");
        if (!paths.is_array() || !links.is_array() || paths.size() != mission.steps.size() ||
            links.size() != paths.size()) return {};
        for (int i = 0; i < original.nodes_size(); ++i) {
            const auto& step = original.nodes(i);
            const std::string sid = "s" + std::to_string(i);
            const auto& move = step.move();
            if (step.id() != sid || !step.has_move() || !move.has_released_nodes() ||
                move.released_nodes() != 1 || move.nodes_size() < 1 ||
                move.edges_size() != move.nodes_size() - 1) return {};
            if (paths[i].size() != static_cast<std::size_t>(move.nodes_size()) ||
                links[i].size() != static_cast<std::size_t>(move.edges_size()) ||
                step.name() != mission.steps[i].node_id) return {};
            if (i && paths[i].front() != paths[i - 1].back()) return {};
            for (int j = 0; j < move.nodes_size(); ++j) {
                if (paths[i][j] != move.nodes(j).node_id() ||
                    (j && links[i][j - 1] != move.edges(j - 1).edge_id())) return {};
            }
            traffic::ProtectedRoute geometry;
            if (!set_prefix(geometry, move, graph, move.nodes_size())) return {};
            const auto goal = graph.find_node(mission.steps[i].node_id);
            const auto dest = graph.find_node(move.nodes(move.nodes_size()-1).node_id());
            if (!goal || !dest) return {};
            const auto targets = graph.arrival_nodes(*goal);
            if (std::ranges::find(targets, *dest) == targets.end()) return {};
            auto& g = a.steps.emplace_back();
            g.base.robot = mission.robot_id;
            g.base.map = mission.map_id;
            g.base.version = graph.version;
            g.base.key = mission.id + "/" + std::to_string(attempt) + "/" + sid;
            if (!set_prefix(g.base, move, graph, 1) || (i == 0 && !snapshot_matches(saved, attempt, g))) return {};
            const auto* route = &move;
            if (const auto it = extensions.find(sid); it != extensions.end()) {
                for (const auto& [rev, cmd] : it->second) {
                    dp::ExtendMissionRequest req;
                    if (rev != g.revision + 1 || !req.ParseFromString(cmd->request_proto()) ||
                        req.mission_id() != mission.id || req.move_node_id() != sid ||
                        req.revision() != rev)
                        return {};

                    const auto snapshot = json::parse(cmd->recovery_json());
                    const auto reached = snapshot.at("protectedBase").at("reached").get<std::size_t>();
                    const auto issued = g.released_by_revision.back();
                    const auto released = req.has_released_nodes() ? req.released_nodes() : issued;
                    if (req.has_replace_tail()) {
                        auto replacement = *route;
                        if (!replay_tail(replacement, req.replace_tail(), graph, issued, reached)) return {};
                        route = &g.tails.emplace(rev, std::move(replacement)).first->second;
                    } else if (released <= issued) {
                        return {};
                    }
                    // Даже без ответа от dispatch сохраняем весь новый выданный префикс.
                    if (reached < g.base.reached || !set_prefix(g.base, *route, graph, released) ||
                        !snapshot_matches(snapshot, attempt, g)) return {};
                    g.revision = rev;
                    g.released_by_revision.push_back(released);
                    g.base.reached = reached;
                }
                extensions.erase(it);
            }
        }
        if (!extensions.empty()) return {};
        if (cancel) {
            const auto snapshot = json::parse(cancel->recovery_json());
            auto held = std::ranges::find_if(a.steps, [&](const Grant& g) { return snapshot_matches(snapshot, attempt, g); });
            if (held == a.steps.end()) return {};
            const auto reached = snapshot.at("protectedBase").at("reached").get<std::size_t>();
            held->base.reached = std::max(held->base.reached, reached);
            a.cancel = true;
        }
    } catch (const json::exception&) {
        return {};
    }
    return a;
}

bool matches_execution(const Authority& a, const Checkpoint& cp) {
    dp::AddMissionRequest receipt;
    return !cp.accepted_add().empty() && receipt.ParseFromString(cp.accepted_add()) &&
           MessageDifferencer::Equals(receipt, a.add) && cp.has_executed_mission() &&
           matches_route(a, cp.executed_mission(), cp.status());
}

std::optional<int> resumable_step(const Authority& a, const fms1::Mission& effective,
                                  const fms1::MissionStatus& status) {
    if (a.cancel || status.mission_id() != effective.mission_id() || status.robot_id() != effective.robot_id() ||
        (status.state() != fms1::MISSION_STATE_RUNNING && status.state() != fms1::MISSION_STATE_PAUSED) ||
        !matches_route(a, effective, status)) return {};

    int index = 0;
    while (index < effective.nodes_size() && effective.nodes(index).id() != status.current_node_id()) ++index;
    if (index == effective.nodes_size()) return {};
    for (int i = 0; i < effective.nodes_size(); ++i) {
        const auto& grant = a.steps[i];
        if (i > index) {
            if (grant.revision) return {};
            continue;
        }
        const auto& step = status.steps(i);
        const auto& p = step.move();
        const auto& move = effective.nodes(i).move();
        // Пока робот не подтвердил последнюю возможную выдачу, резерв не сужаем.
        if (!step.has_move() || !compatible_progress(p, move, grant) ||
            p.revision() != grant.revision || p.confirmed_revision() != grant.revision ||
            !p.update_rejected().empty() || p.last_node_index() < grant.base.reached ||
            (i < index && (step.state() != fms1::STEP_STATE_COMPLETED ||
                           p.last_node_index() + 1 != p.total_nodes()))) return {};
    }
    return index;
}

std::optional<ObservedMove> observe_move(const Checkpoint& cp, const dp::GetMissionRequest& request,
    const dp::GetMissionResponse& reply, const fms1::RobotStatus& robot, const ObservedMove* previous) {
    const auto& mission = reply.mission();
    const auto& state = reply.status();
    const auto& id = request.mission_id();
    if (id.empty() || request.expected_instance_id().empty() || request.expected_robot_id().empty() ||
        !request.has_expected_add_attempt() || !reply.has_add_attempt() || !cp.has_add_attempt() ||
        reply.instance_id() != request.expected_instance_id() ||
        reply.add_attempt() != request.expected_add_attempt() || cp.add_attempt() != reply.add_attempt() ||
        robot.robot_id() != request.expected_robot_id() || cp.robot_id() != robot.robot_id() ||
        mission.robot_id() != robot.robot_id() || state.robot_id() != robot.robot_id() ||
        cp.mission_id() != id || mission.mission_id() != id || state.mission_id() != id ||
        cp.kind() != Checkpoint::ACTIVE || !cp.has_grant_update() || !cp.has_status() ||
        cp.status().current_node_id() != cp.grant_step() || cp.status().steps_size() != mission.nodes_size() ||
        state.state() != fms1::MISSION_STATE_RUNNING || cp.grant_step() != state.current_node_id() ||
        !google::protobuf::util::MessageDifferencer::Equals(cp.executed_mission(), mission) ||
        mission.nodes_size() != state.steps_size()) return {};

    for (int i = 0; i < mission.nodes_size(); ++i) {
        const auto& node = mission.nodes(i);
        if (node.id() != state.current_node_id()) continue;
        const auto& step = state.steps(i);
        const auto& move = node.move();
        const auto& progress = step.move();
        if (node.id() != "s" + std::to_string(i) || !node.has_move() ||
            step.node_id() != node.id() || step.state() != fms1::STEP_STATE_RUNNING ||
            step.attempts() != 1 || !step.has_move() || !move.has_released_nodes() ||
            !move.nodes_size() || !robot.localized() || !robot.has_pose() ||
            move.nodes(0).map_id() != robot.pose().map_id() ||
            progress.released_nodes() != move.released_nodes() || progress.last_node_id().empty() ||
            progress.revision() != progress.confirmed_revision() || !progress.update_rejected().empty() ||
            cp.grant_order() != robot.observed_order().order_id() ||
            cp.grant_update() != progress.confirmed_revision() ||
            !recovery_assessment::matches_move(robot, id, i, progress)) return {};
        const auto& committed = cp.status().steps(i);
        if (committed.node_id() != step.node_id() || committed.attempts() > 1 ||
            (committed.has_move() && progress.last_node_index() < committed.move().last_node_index())) return {};
        if (previous && previous->add_attempt == reply.add_attempt() &&
            (i < previous->step || (i == previous->step &&
            (progress.last_node_index() < previous->progress.last_node_index() ||
             progress.released_nodes() < previous->progress.released_nodes() ||
             progress.revision() < previous->progress.revision())))) return {};

        std::vector<std::string> nodes, edges;
        for (const auto& n : move.nodes()) nodes.push_back(n.node_id());
        for (const auto& e : move.edges()) edges.push_back(e.edge_id());
        auto parts = split_route(nodes, edges, progress);
        if (parts) return ObservedMove{reply.add_attempt(), i, progress, std::move(*parts)};
        break;
    }
    return {};
}

std::optional<ObservedMove> observe_unpublished(const Checkpoint& cp,
    const fms::dispatch::v1::GetMissionRequest& request, const fms::dispatch::v1::GetMissionResponse& reply,
    const fms::v1::RobotStatus& robot, const ObservedMove* previous,
    const fms::dispatch::v1::ExtendMissionRequest& pending, std::span<const Command> journal) {
    if (!reply.has_unpublished_revision() || !cp.has_grant_update() || !pending.revision() ||
        pending.revision() != reply.unpublished_revision() || pending.revision() != cp.grant_update() ||
        pending.mission_id() != cp.mission_id() || pending.move_node_id() != cp.grant_step() ||
        pending.move_node_id() != "s0" || !pending.has_released_nodes() || pending.has_replace_tail() ||
        cp.executed_mission().nodes_size() != 1 || !cp.executed_mission().nodes(0).has_move() ||
        reply.status().steps_size() != 1 || !reply.status().steps(0).has_move()) return {};

    const auto& committed = cp.executed_mission().nodes(0).move();
    const auto& live = reply.status().steps(0).move();
    if (!committed.has_released_nodes() || committed.released_nodes() != pending.released_nodes() ||
        pending.released_nodes() > static_cast<std::uint32_t>(committed.nodes_size()) ||
        !live.released_nodes() || live.released_nodes() >= pending.released_nodes() ||
        live.confirmed_revision() != pending.revision() - 1) return {};
    dp::AddMissionRequest original;
    if (!original.ParseFromString(cp.accepted_add()) || original.mission().nodes_size() != 1 ||
        original.attempt() != cp.add_attempt() || original.mission().robot_id() != cp.robot_id() ||
        original.mission().mission_id() != cp.mission_id()) return {};
    bool prior_grant = !live.confirmed_revision() && original.mission().nodes(0).id() == pending.move_node_id() &&
        original.mission().nodes(0).move().released_nodes() == live.released_nodes();
    const auto bytes = pending.SerializeAsString();
    int exact = 0;
    for (const auto& cmd : journal) {
        if (cmd.kind() != db::CONTROL_COMMAND_KIND_EXTEND_MISSION || cmd.mission_id() != cp.mission_id() ||
            cmd.robot_id() != cp.robot_id() || cmd.attempt() != cp.add_attempt() ||
            cmd.move_node_id() != pending.move_node_id()) continue;
        if (cmd.revision() == pending.revision() && cmd.request_proto() == bytes) ++exact;
        if (live.confirmed_revision() && cmd.revision() == live.confirmed_revision()) {
            dp::ExtendMissionRequest prior;
            prior_grant = prior.ParseFromString(cmd.request_proto()) && prior.mission_id() == cp.mission_id() &&
                prior.move_node_id() == pending.move_node_id() && prior.revision() == live.confirmed_revision() &&
                prior.has_released_nodes() && prior.released_nodes() == live.released_nodes() && !prior.has_replace_tail();
        }
    }
    if (!prior_grant || exact != 1) return {};

    // Retain the complete committed geometry and its absolute position lower
    // bound. Compare the physical report against the immediately preceding grant.
    auto preceding = cp;
    preceding.set_grant_update(live.confirmed_revision());
    preceding.mutable_executed_mission()->mutable_nodes(0)->mutable_move()->set_released_nodes(live.released_nodes());
    return observe_move(preceding, request, reply, robot, previous);
}

Decision terminal(const Authority& a, const Graph& graph, const Checkpoint& cp) {
    const auto& mission = a.add.mission();
    const auto& s = cp.status();
    if (cp.kind() != Checkpoint::CONFIRMED_TERMINAL || !cp.has_add_attempt() ||
        !matches_execution(a, cp) ||
        cp.add_attempt() != a.add.attempt() || !cp.checkpoint_version() || !cp.has_status() ||
        cp.mission_id() != mission.mission_id() || s.mission_id() != cp.mission_id() ||
        cp.robot_id() != mission.robot_id() || s.robot_id() != cp.robot_id() ||
        !s.current_node_id().empty() || s.steps_size() != mission.nodes_size() ||
        a.steps.size() != static_cast<size_t>(s.steps_size()) || a.steps.empty()) return {};
    const bool completed = s.state() == fms1::MISSION_STATE_COMPLETED;
    if (!completed && (s.state() != fms1::MISSION_STATE_CANCELED || !a.cancel)) return {};

    int last = -1;
    bool whole_route = true;
    bool predecessors_clear = true;
    for (int i = 0; i < s.steps_size(); ++i) {
        const auto& st = s.steps(i);
        const auto& g = a.steps[i];
        const auto& n = mission.nodes(i);
        if (st.node_id() != n.id() || g.base.map != graph.map_id || g.base.version != graph.version)
            return {};
        if (st.attempts() == 0) {
            if (completed || st.has_move() || g.revision ||
                (st.state() != fms1::STEP_STATE_PENDING && st.state() != fms1::STEP_STATE_CANCELED))
                return {};
            continue;
        }
        if (last + 1 != i ||
            (st.attempts() > 1 && (n.on_failure() != fms1::FAILURE_ACTION_RETRY ||
                                   st.attempts() - 1 > n.max_retries())) ||
            (st.state() == fms1::STEP_STATE_SKIPPED && n.on_failure() != fms1::FAILURE_ACTION_SKIP)) return {};
        predecessors_clear = whole_route;
        last = i;
        if (st.state() != fms1::STEP_STATE_COMPLETED && st.state() != fms1::STEP_STATE_SKIPPED &&
            (completed || st.state() != fms1::STEP_STATE_CANCELED)) return {};
        if (!st.has_move()) {
            whole_route = false;
            continue;
        }
        const auto& p = st.move();
        if (!compatible_progress(p, cp.executed_mission().nodes(i).move(), g)) return {};
        if (st.state() != fms1::STEP_STATE_COMPLETED || p.waiting_for_release() ||
            !std::ranges::all_of(st.actions(), [](const auto& act) { return act.status() == fms1::ACTION_STATUS_FINISHED; }) ||
            p.confirmed_revision() != g.revision ||
            p.revision() != g.revision || !p.update_rejected().empty() ||
            p.last_node_index() + 1 != p.total_nodes()) whole_route = false;
    }
    if (last < 0) return {};
    const auto& step = s.steps(last);
    if (!completed && step.state() != fms1::STEP_STATE_CANCELED) return {};
    const auto& grant = a.steps[last];
    Decision result{true, predecessors_clear, grant.base, std::nullopt};
    if (!step.has_move() || !predecessors_clear || (completed && !whole_route)) return result;
    const auto& p = step.move();
    auto order_id = mission.mission_id() + "-" + step.node_id();
    if (step.attempts() > 1) order_id += "-a" + std::to_string(step.attempts());
    if (p.last_node_index() < grant.base.reached || p.released_nodes() != grant.base.nodes.size() ||
        p.confirmed_revision() != grant.revision || !p.update_rejected().empty() ||
        !cp.has_grant_update() || cp.grant_order() != order_id || cp.grant_step() != step.node_id())
        return result;
    // A canceled robot near the departure node can already be physically on the edge.
    if (!completed && p.last_node_index() + 1 != p.released_nodes()) return result;
    result.expected_stop = Decision::Stop{p.last_node_id(), order_id, cp.grant_update(), p.last_node_index()};
    return result;
}

bool Decision::stopped_on_node(const Graph& graph, const fms1::RobotStatus* robot) const {
    if (!held || !expected_stop || !robot || robot->robot_id() != held->robot ||
        graph.map_id != held->map || graph.version != held->version || !robot->mission_id().empty() ||
        robot->connection() != fms1::CONNECTION_STATE_ONLINE || !robot->has_observed_order() ||
        !::stopped_on_node(*robot, graph, expected_stop->node)) return false;
    const auto& obs = robot->observed_order();
    return obs.idle() && obs.order_id() == expected_stop->order && obs.update_id() == expected_stop->update &&
           obs.node_sequence() == 2ULL * expected_stop->index;
}

} // namespace execution_recovery
