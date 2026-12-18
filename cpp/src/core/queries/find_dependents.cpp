#include "core/queries/find_dependents.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qdcg::core::queries {

namespace {

constexpr std::int64_t kDefaultDepth = 3;

struct DependentNode {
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
  std::int64_t depth;
};

struct DependentEdge {
  std::uint64_t src;
  std::uint64_t dst;
  EdgeKind kind;
  EdgeLocation location;
};

struct FindDependentsResult {
  std::vector<DependentNode> nodes;
  std::vector<DependentEdge> edges;
};

nlohmann::ordered_json to_json(const FindDependentsResult &result) {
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
        {"depth", node.depth},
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

bool is_dependency_kind(EdgeKind kind) {
  return kind == EdgeKind::Calls || kind == EdgeKind::References ||
         kind == EdgeKind::Inherits || kind == EdgeKind::Imports;
}

} // namespace

nlohmann::ordered_json find_dependents(const Graph &graph,
                                       const QueryRequest &query) {
  if (query.context < 0)
    return make_error_response("find_dependents",
                               "context must be non-negative");

  const std::int64_t max_depth =
      query.context == 0 ? kDefaultDepth : query.context;

  std::vector<NodeId> seeds;
  std::unordered_set<NodeId> seed_seen;

  const auto add_seed = [&](NodeId id) {
    const Node *node = graph.node(id);

    if (!node)
      return;

    if (seed_seen.insert(id).second)
      seeds.push_back(id);
  };

  for (NodeId id : resolve_symbol_candidates(graph, query.symbol))
    add_seed(id);

  for (NodeId id : resolve_file_candidates(graph, query.symbol))
    add_seed(id);

  std::sort(seeds.begin(), seeds.end());

  std::unordered_map<NodeId, std::uint64_t> json_id;
  std::vector<DependentNode> nodes;
  std::vector<DependentEdge> edges;
  std::deque<std::pair<NodeId, std::int64_t>> queue;
  std::unordered_set<NodeId> visited;

  for (NodeId seed : seeds) {
    const Node *node = graph.node(seed);
    if (!node)
      continue;

    const std::uint64_t json_node_id = nodes.size();
    json_id[seed] = json_node_id;

    const FileRecord *file = graph.file(node->file_id);

    nodes.push_back(DependentNode{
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
        .depth = 0,
    });

    if (visited.insert(seed).second)
      queue.emplace_back(seed, 0);
  }

  while (!queue.empty()) {
    auto [current, depth] = queue.front();
    queue.pop_front();

    if (depth >= max_depth)
      continue;

    for (EdgeId eid : graph.in_edges(current)) {
      const Edge &edge = graph.edges[eid];

      if (!is_dependency_kind(edge.kind))
        continue;

      if (edge.src == edge.dst)
        continue;

      const Node *dependent = graph.node(edge.src);

      if (!dependent)
        continue;

      auto it = json_id.find(edge.src);

      if (it == json_id.end()) {
        const std::uint64_t json_node_id = nodes.size();
        json_id[edge.src] = json_node_id;

        const FileRecord *file = graph.file(dependent->file_id);

        nodes.push_back(DependentNode{
            .id = json_node_id,
            .file = file ? file->path : "",
            .line = dependent->start_line,
            .end_line = dependent->end_line,
            .name = dependent->name,
            .qualified_name = dependent->qualified_name,
            .kind = dependent->kind,
            .visibility = dependent->visibility,
            .modifiers = dependent->modifiers,
            .decorators = dependent->decorators,
            .depth = depth + 1,
        });

        it = json_id.find(edge.src);
      }

      edges.push_back(DependentEdge{
          .src = it->second,
          .dst = json_id.at(current),
          .kind = edge.kind,
          .location = edge.location,
      });

      if (visited.insert(edge.src).second)
        queue.emplace_back(edge.src, depth + 1);
    }
  }

  return make_success_response(
      "find_dependents",
      to_json(FindDependentsResult{std::move(nodes), std::move(edges)}));
}

} // namespace qdcg::core::queries
