#include "move_tail.hpp"

#include <algorithm>
#include <cmath>

#include <google/protobuf/util/message_differencer.h>
#include "fleet_dispatch.pb.h"

namespace fms::move_tail {

std::string rebuild(const v1::MoveStep& current, const dispatch::v1::RouteTail& tail,
                    std::uint32_t issued, std::uint32_t wanted, std::string_view order_id,
                    v1::MoveStep& result) {
    const auto total = static_cast<std::uint32_t>(current.nodes_size());
    if (!issued || issued > total || current.edges_size() != current.nodes_size() - 1 ||
        tail.from_index() < issued - 1 || tail.from_index() >= total ||
        tail.edges_size() != tail.nodes_size() || wanted < issued) {
        return "tail: invalid anchor, edges or released count";
    }

    const auto has_actions = [](const auto& item) { return !item.actions().empty(); };
    const int last = current.nodes_size() - 1;
    const int anchor = static_cast<int>(tail.from_index());
    const auto& actions = current.nodes(last).actions();
    if (std::any_of(current.nodes().begin(), current.nodes().end() - 1, has_actions) ||
        std::ranges::any_of(current.edges(), has_actions) ||
        std::ranges::any_of(tail.nodes(), has_actions) ||
        std::ranges::any_of(tail.edges(), has_actions)) {
        return "tail: actions are only allowed at the original destination";
    }
    if (!actions.empty() && (order_id.empty() || anchor == last || tail.nodes().empty() ||
        !std::ranges::all_of(actions, [](const auto& a) { return is_load_action(a.action_type()); }))) {
        return "tail: only unissued pick and drop actions can be preserved";
    }

    const auto& map = current.nodes(anchor).map_id();
    for (const auto& node : tail.nodes()) {
        if (node.map_id() != map || !std::isfinite(node.x()) || !std::isfinite(node.y()) ||
            !std::isfinite(node.theta()) || !std::isfinite(node.allowed_deviation_xy()) ||
            node.allowed_deviation_xy() < 0 || !std::isfinite(node.allowed_deviation_theta()) ||
            node.allowed_deviation_theta() < 0) {
            return "tail: invalid node geometry or map";
        }
    }
    for (const auto& edge : tail.edges()) {
        if (edge.has_maximum_speed() &&
            (!std::isfinite(edge.maximum_speed()) || edge.maximum_speed() <= 0)) {
            return "tail: invalid edge speed";
        }
        if (!std::isfinite(edge.orientation())) return "tail: invalid edge orientation";
    }

    auto next = current;
    // У стыка сохраняются исходный узел, входящее ребро и их индексы.
    next.mutable_nodes()->DeleteSubrange(anchor + 1, last - anchor);
    next.mutable_edges()->DeleteSubrange(anchor, current.edges_size() - anchor);
    next.mutable_nodes()->MergeFrom(tail.nodes());
    next.mutable_edges()->MergeFrom(tail.edges());
    if (wanted > static_cast<std::uint32_t>(next.nodes_size())) return "tail: invalid released count";

    auto goal = current.nodes(last);
    goal.clear_actions();
    auto* destination = next.mutable_nodes(next.nodes_size() - 1);
    if (!google::protobuf::util::MessageDifferencer::Equals(goal, *destination)) {
        return "tail: destination must stay the same";
    }
    if (!actions.empty()) {
        // Индекс конечного узла мог измениться. Робот и журнал уже знают
        // actionId первого order, поэтому сохраняем ID по старому индексу.
        *destination->mutable_actions() = actions;
        const auto prefix = node_action_prefix(order_id, last);
        for (int i = 0; i < destination->actions_size(); ++i) {
            auto* action = destination->mutable_actions(i);
            if (action->action_id().empty()) action->set_action_id(generated_action_id(prefix, i));
        }
    }
    next.set_released_nodes(wanted);
    result.Swap(&next);
    return {};
}

} // namespace fms::move_tail
