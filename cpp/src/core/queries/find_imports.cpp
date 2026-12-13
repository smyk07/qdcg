#include "core/queries/find_imports.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct FileNode {
  std::string file;
  std::string name;
  std::string qualified_name;
};

struct FindImportsResult {
  std::vector<FileNode> nodes;
};

nlohmann::ordered_json to_json(const FindImportsResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    out["nodes"].push_back({
        {"file", node.file},
        {"name", node.name},
        {"qualified_name", node.qualified_name},
        {"kind", "file"},
    });
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_imports(const Graph &graph,
                                    const QueryRequest &query) {
  std::unordered_set<NodeId> seen;
  std::vector<FileNode> nodes;

  for (NodeId target : resolve_file_candidates(graph, query.symbol)) {
    for (EdgeId eid : graph.out_edges(target)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Imports)
        continue;

      const Node *imported = graph.node(edge.dst);

      if (!imported || imported->kind != NodeKind::File)
        continue;

      if (!seen.insert(imported->id).second)
        continue;

      const FileRecord *file = graph.file(imported->file_id);

      nodes.push_back(FileNode{
          .file = file ? file->path : "",
          .name = imported->name,
          .qualified_name = imported->qualified_name,
      });
    }
  }

  std::sort(
      nodes.begin(), nodes.end(),
      [](const FileNode &a, const FileNode &b) { return a.file < b.file; });

  return make_success_response("find_imports",
                               to_json(FindImportsResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
