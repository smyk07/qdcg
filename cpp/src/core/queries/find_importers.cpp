#include "core/queries/find_importers.hpp"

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

struct FindImportersResult {
  std::vector<FileNode> nodes;
};

nlohmann::ordered_json to_json(const FindImportersResult &result) {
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

nlohmann::ordered_json find_importers(const Graph &graph,
                                      const QueryRequest &query) {
  std::unordered_set<NodeId> seen;
  std::vector<FileNode> nodes;

  for (NodeId target : resolve_file_candidates(graph, query.symbol)) {
    for (EdgeId eid : graph.in_edges(target)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Imports)
        continue;

      const Node *importer = graph.node(edge.src);

      if (!importer || importer->kind != NodeKind::File)
        continue;

      if (!seen.insert(importer->id).second)
        continue;

      const FileRecord *file = graph.file(importer->file_id);

      nodes.push_back(FileNode{
          .file = file ? file->path : "",
          .name = importer->name,
          .qualified_name = importer->qualified_name,
      });
    }
  }

  std::sort(
      nodes.begin(), nodes.end(),
      [](const FileNode &a, const FileNode &b) { return a.file < b.file; });

  return make_success_response("find_importers",
                               to_json(FindImportersResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
