#include "core/queries/find_subclasses.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct ClassNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
  std::vector<std::uint64_t> base_lines;
};

struct FindSubclassesResult {
  std::vector<ClassNode> nodes;
};

nlohmann::ordered_json to_json(const FindSubclassesResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    nlohmann::ordered_json item = {
        {"file", node.file},
        {"line", node.line},
        {"end_line", node.end_line},
        {"name", node.name},
        {"qualified_name", node.qualified_name},
        {"kind", qdcg::core::queries::to_json(node.kind)},
        {"visibility", qdcg::core::queries::to_json(node.visibility)},
        {"modifiers", qdcg::core::queries::to_json(node.modifiers)},
        {"decorators", qdcg::core::queries::to_json(node.decorators)},
    };

    if (!node.base_lines.empty())
      item["base_lines"] = node.base_lines;

    out["nodes"].push_back(std::move(item));
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_subclasses(const Graph &graph,
                                       const QueryRequest &query) {
  std::unordered_map<NodeId, std::size_t> node_index;
  std::vector<ClassNode> nodes;

  for (NodeId target : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *target_node = graph.node(target);

    if (!target_node || target_node->kind != NodeKind::Class)
      continue;

    for (EdgeId eid : graph.in_edges(target)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Inherits)
        continue;

      const Node *derived = graph.node(edge.src);

      if (!derived || derived->kind != NodeKind::Class)
        continue;

      auto [it, inserted] = node_index.try_emplace(derived->id, nodes.size());
      if (inserted) {
        const FileRecord *file = graph.file(derived->file_id);
        nodes.push_back(ClassNode{
            .file = file ? file->path : "",
            .line = derived->start_line,
            .end_line = derived->end_line,
            .name = derived->name,
            .qualified_name = derived->qualified_name,
            .kind = derived->kind,
            .visibility = derived->visibility,
            .modifiers = derived->modifiers,
            .decorators = derived->decorators,
            .base_lines = {},
        });
      }

      if (edge.location.line != 0)
        nodes[it->second].base_lines.push_back(edge.location.line);
    }
  }

  for (auto &node : nodes) {
    std::sort(node.base_lines.begin(), node.base_lines.end());
    node.base_lines.erase(
        std::unique(node.base_lines.begin(), node.base_lines.end()),
        node.base_lines.end());
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const ClassNode &a, const ClassNode &b) {
              if (a.file != b.file)
                return a.file < b.file;

              if (a.line != b.line)
                return a.line < b.line;

              return a.qualified_name < b.qualified_name;
            });

  return make_success_response("find_subclasses",
                               to_json(FindSubclassesResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
