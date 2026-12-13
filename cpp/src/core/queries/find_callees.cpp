#include "core/queries/find_callees.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct CallNode {
  std::string file;
  std::uint64_t line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
};

struct FindCalleesResult {
  std::vector<CallNode> nodes;
};

nlohmann::ordered_json to_json(const FindCalleesResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    out["nodes"].push_back({
        {"file", node.file},
        {"line", node.line},
        {"name", node.name},
        {"qualified_name", node.qualified_name},
        {"kind", qdcg::core::queries::to_json(node.kind)},
    });
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_callees(const Graph &graph,
                                    const QueryRequest &query) {
  std::unordered_set<NodeId> seen;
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

      if (!seen.insert(callee->id).second)
        continue;

      const FileRecord *file = graph.file(callee->file_id);

      nodes.push_back(CallNode{
          .file = file ? file->path : "",
          .line = callee->start_line,
          .name = callee->name,
          .qualified_name = callee->qualified_name,
          .kind = callee->kind,
      });
    }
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
