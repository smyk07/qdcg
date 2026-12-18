#include "core/queries/find_overrides.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_set>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct OverrideNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
};

struct FindOverridesResult {
  std::vector<OverrideNode> nodes;
};

nlohmann::ordered_json to_json(const FindOverridesResult &result) {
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
    });
  }

  return out;
}

NodeId enclosing_class(const Graph &graph, const Node &method) {
  for (EdgeId eid : graph.in_edges(method.id)) {
    const Edge &edge = graph.edges[eid];

    if (edge.kind != EdgeKind::Contains)
      continue;

    const Node *parent = graph.node(edge.src);

    if (parent && parent->kind == NodeKind::Class)
      return parent->id;
  }

  const auto dot = method.qualified_name.rfind('.');
  if (dot == std::string::npos)
    return kInvalidNodeId;

  const std::string parent_name = method.qualified_name.substr(0, dot);

  for (NodeId id : graph.find_exact(parent_name)) {
    const Node *parent = graph.node(id);
    if (parent && parent->kind == NodeKind::Class)
      return parent->id;
  }

  return kInvalidNodeId;
}

void collect_methods(const Graph &graph, NodeId class_id,
                     const std::string &name, std::unordered_set<NodeId> &seen,
                     std::vector<OverrideNode> &nodes) {
  for (EdgeId eid : graph.out_edges(class_id)) {
    const Edge &edge = graph.edges[eid];

    if (edge.kind != EdgeKind::Contains)
      continue;

    const Node *method = graph.node(edge.dst);

    if (!method || method->kind != NodeKind::Method || method->name != name)
      continue;

    if (!seen.insert(method->id).second)
      continue;

    const FileRecord *file = graph.file(method->file_id);

    nodes.push_back(OverrideNode{
        .file = file ? file->path : "",
        .line = method->start_line,
        .end_line = method->end_line,
        .name = method->name,
        .qualified_name = method->qualified_name,
        .kind = method->kind,
        .visibility = method->visibility,
        .modifiers = method->modifiers,
        .decorators = method->decorators,
    });
  }
}

} // namespace

nlohmann::ordered_json find_overrides(const Graph &graph,
                                      const QueryRequest &query) {
  std::unordered_set<NodeId> seen_methods;
  std::vector<OverrideNode> nodes;

  for (NodeId candidate : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *target = graph.node(candidate);

    if (!target || target->kind != NodeKind::Method)
      continue;

    const NodeId parent_class = enclosing_class(graph, *target);
    if (parent_class == kInvalidNodeId)
      continue;

    std::deque<NodeId> queue{parent_class};
    std::unordered_set<NodeId> visited_classes{parent_class};

    while (!queue.empty()) {
      const NodeId current = queue.front();
      queue.pop_front();

      for (EdgeId eid : graph.out_edges(current)) {
        const Edge &edge = graph.edges[eid];

        if (edge.kind != EdgeKind::Inherits)
          continue;

        const Node *base = graph.node(edge.dst);

        if (!base || base->kind != NodeKind::Class)
          continue;

        collect_methods(graph, base->id, target->name, seen_methods, nodes);

        if (visited_classes.insert(base->id).second)
          queue.push_back(base->id);
      }
    }
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const OverrideNode &a, const OverrideNode &b) {
              if (a.file != b.file)
                return a.file < b.file;

              if (a.line != b.line)
                return a.line < b.line;

              return a.qualified_name < b.qualified_name;
            });

  return make_success_response("find_overrides",
                               to_json(FindOverridesResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
