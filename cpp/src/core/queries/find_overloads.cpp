#include "core/queries/find_overloads.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_set>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct OverloadNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
  std::string role;
};

struct FindOverloadsResult {
  std::vector<OverloadNode> nodes;
};

nlohmann::ordered_json to_json(const FindOverloadsResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    out["nodes"].push_back({
        {"file", node.file},
        {"line", node.line},
        {"end_line", node.end_line},
        {"name", node.name},
        {"qualified_name", node.qualified_name},
        {"kind", qdcg::core::queries::to_json(node.kind)},
        {"visibility", qdcg::core::queries::to_json(node.visibility)},
        {"modifiers", qdcg::core::queries::to_json(node.modifiers)},
        {"decorators", qdcg::core::queries::to_json(node.decorators)},
        {"role", node.role},
    });
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_overloads(const Graph &graph,
                                      const QueryRequest &query) {
  std::unordered_set<NodeId> seen_group_members;
  std::vector<OverloadNode> nodes;

  for (NodeId candidate : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *target = graph.node(candidate);

    if (!target || (target->kind != NodeKind::Function &&
                    target->kind != NodeKind::Method))
      continue;

    std::vector<const Node *> group;
    bool has_overload = false;

    for (const Node &node : graph.nodes) {
      if (node.file_id != target->file_id ||
          node.qualified_name != target->qualified_name ||
          (node.kind != NodeKind::Function && node.kind != NodeKind::Method))
        continue;

      group.push_back(&node);
      has_overload = has_overload || node.modifiers.is_overload;
    }

    if (!has_overload)
      continue;

    for (const Node *node : group) {
      if (!seen_group_members.insert(node->id).second)
        continue;

      const FileRecord *file = graph.file(node->file_id);

      nodes.push_back(OverloadNode{
          .file = file ? file->path : "",
          .line = node->start_line,
          .end_line = node->end_line,
          .name = node->name,
          .qualified_name = node->qualified_name,
          .kind = node->kind,
          .visibility = node->visibility,
          .modifiers = node->modifiers,
          .decorators = node->decorators,
          .role = node->modifiers.is_overload ? "overload" : "implementation",
      });
    }
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const OverloadNode &a, const OverloadNode &b) {
              if (a.file != b.file)
                return a.file < b.file;

              if (a.line != b.line)
                return a.line < b.line;

              return a.qualified_name < b.qualified_name;
            });

  return make_success_response("find_overloads",
                               to_json(FindOverloadsResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
