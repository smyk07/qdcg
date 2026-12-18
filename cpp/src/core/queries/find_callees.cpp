#include "core/queries/find_callees.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct CallNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
  std::vector<EdgeLocation> call_sites;
};

struct FindCalleesResult {
  std::vector<CallNode> nodes;
};

nlohmann::ordered_json to_json(const FindCalleesResult &result) {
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

    if (!node.call_sites.empty()) {
      item["call_sites"] = nlohmann::ordered_json::array();
      for (const auto &site : node.call_sites) {
        item["call_sites"].push_back({
            {"line", site.line},
            {"column", site.column},
        });
      }
    }

    out["nodes"].push_back(std::move(item));
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_callees(const Graph &graph,
                                    const QueryRequest &query) {
  std::unordered_map<NodeId, std::size_t> node_index;
  std::vector<CallNode> nodes;

  for (NodeId target : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *target_node = graph.node(target);

    if (!target_node || target_node->kind == NodeKind::File)
      continue;

    for (EdgeId eid : graph.out_edges(target)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Calls)
        continue;

      const Node *callee = graph.node(edge.dst);

      if (!callee || callee->kind == NodeKind::File)
        continue;

      auto [it, inserted] = node_index.try_emplace(callee->id, nodes.size());
      if (inserted) {
        const FileRecord *file = graph.file(callee->file_id);
        nodes.push_back(CallNode{
            .file = file ? file->path : "",
            .line = callee->start_line,
            .end_line = callee->end_line,
            .name = callee->name,
            .qualified_name = callee->qualified_name,
            .kind = callee->kind,
            .visibility = callee->visibility,
            .modifiers = callee->modifiers,
            .decorators = callee->decorators,
            .call_sites = {},
        });
      }

      if (edge.location.line != 0)
        nodes[it->second].call_sites.push_back(edge.location);
    }
  }

  for (auto &node : nodes) {
    std::sort(node.call_sites.begin(), node.call_sites.end(),
              [](const EdgeLocation &a, const EdgeLocation &b) {
                if (a.line != b.line)
                  return a.line < b.line;
                return a.column < b.column;
              });
    node.call_sites.erase(
        std::unique(node.call_sites.begin(), node.call_sites.end(),
                    [](const EdgeLocation &a, const EdgeLocation &b) {
                      return a.line == b.line && a.column == b.column;
                    }),
        node.call_sites.end());
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const CallNode &a, const CallNode &b) {
              if (a.file != b.file)
                return a.file < b.file;

              if (a.line != b.line)
                return a.line < b.line;

              return a.qualified_name < b.qualified_name;
            });

  return make_success_response("find_callees",
                               to_json(FindCalleesResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
