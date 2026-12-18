#include "core/queries/call_graph.hpp"

#include "core/queries/common.hpp"

#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct CGNode {
  std::uint64_t id;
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

struct CGEdge {
  std::uint64_t src;
  std::uint64_t dst;
  EdgeKind kind;
  EdgeLocation location;
};

struct CallGraphResult {
  std::vector<CGNode> nodes;
  std::vector<CGEdge> edges;
};

nlohmann::ordered_json to_json(const CallGraphResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
      {"edges", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    out["nodes"].push_back({
        {"id", node.id},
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

  for (const auto &edge : result.edges) {
    out["edges"].push_back({
        {"src", edge.src},
        {"dst", edge.dst},
        {"kind", qdcg::core::queries::to_json(edge.kind)},
        {"line", edge.location.line},
        {"column", edge.location.column},
    });
  }

  return out;
}

} // namespace

nlohmann::ordered_json call_graph(const Graph &graph,
                                  const QueryRequest &query) {
  std::int64_t max_depth = query.context == 0 ? 3 : query.context;

  std::unordered_map<NodeId, std::uint64_t> json_id;
  std::vector<CGNode> nodes;
  std::vector<CGEdge> edges;

  std::deque<std::pair<NodeId, int>> queue;
  std::unordered_set<NodeId> visited;

  for (NodeId seed : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *node = graph.node(seed);

    if (!node || node->kind == NodeKind::File)
      continue;

    if (!visited.insert(seed).second)
      continue;

    const std::uint64_t json_node_id = nodes.size();
    json_id[seed] = json_node_id;

    const FileRecord *file = graph.file(node->file_id);

    nodes.push_back(CGNode{
        .id = json_node_id,
        .file = file ? file->path : "",
        .line = node->start_line,
        .end_line = node->end_line,
        .name = node->name,
        .qualified_name = node->qualified_name,
        .kind = node->kind,
        .visibility = node->visibility,
        .modifiers = node->modifiers,
        .decorators = node->decorators,
    });

    queue.emplace_back(seed, 0);
  }

  while (!queue.empty()) {
    auto [current, depth] = queue.front();
    queue.pop_front();

    if (depth >= max_depth)
      continue;

    for (EdgeId eid : graph.out_edges(current)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Calls)
        continue;

      const Node *callee = graph.node(edge.dst);

      if (!callee || callee->kind == NodeKind::File)
        continue;

      auto it = json_id.find(edge.dst);

      if (it == json_id.end()) {
        const std::uint64_t json_node_id = nodes.size();
        json_id[edge.dst] = json_node_id;

        const FileRecord *file = graph.file(callee->file_id);

        nodes.push_back(CGNode{
            .id = json_node_id,
            .file = file ? file->path : "",
            .line = callee->start_line,
            .end_line = callee->end_line,
            .name = callee->name,
            .qualified_name = callee->qualified_name,
            .kind = callee->kind,
            .visibility = callee->visibility,
            .modifiers = callee->modifiers,
            .decorators = callee->decorators,
        });

        it = json_id.find(edge.dst);
      }

      edges.push_back(CGEdge{
          .src = json_id.at(current),
          .dst = it->second,
          .kind = edge.kind,
          .location = edge.location,
      });

      if (visited.insert(edge.dst).second)
        queue.emplace_back(edge.dst, depth + 1);
    }
  }

  return make_success_response(
      "call_graph",
      to_json(CallGraphResult{std::move(nodes), std::move(edges)}));
}

} // namespace qdcg::core::queries
