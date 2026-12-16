#include "core/queries/find_imports.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct FileNode {
  std::string file;
  std::string name;
  std::string qualified_name;
  std::vector<std::uint64_t> import_lines;
  Visibility visibility;
  NodeModifiers modifiers;
};

struct FindImportsResult {
  std::vector<FileNode> nodes;
};

nlohmann::ordered_json to_json(const FindImportsResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    nlohmann::ordered_json item = {
        {"file", node.file},
        {"name", node.name},
        {"qualified_name", node.qualified_name},
        {"kind", "file"},
        {"visibility", qdcg::core::queries::to_json(node.visibility)},
        {"modifiers", qdcg::core::queries::to_json(node.modifiers)},
    };

    if (!node.import_lines.empty())
      item["import_lines"] = node.import_lines;

    out["nodes"].push_back(std::move(item));
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_imports(const Graph &graph,
                                    const QueryRequest &query) {
  std::unordered_map<NodeId, std::size_t> node_index;
  std::vector<FileNode> nodes;

  for (NodeId target : resolve_file_candidates(graph, query.symbol)) {
    for (EdgeId eid : graph.out_edges(target)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Imports)
        continue;

      const Node *imported = graph.node(edge.dst);

      if (!imported || imported->kind != NodeKind::File)
        continue;

      auto [it, inserted] = node_index.try_emplace(imported->id, nodes.size());
      if (inserted) {
        const FileRecord *file = graph.file(imported->file_id);
        nodes.push_back(FileNode{
            .file = file ? file->path : "",
            .name = imported->name,
            .qualified_name = imported->qualified_name,
            .import_lines = {},
            .visibility = imported->visibility,
            .modifiers = imported->modifiers,
        });
      }

      if (edge.location.line != 0)
        nodes[it->second].import_lines.push_back(edge.location.line);
    }
  }

  for (auto &node : nodes) {
    std::sort(node.import_lines.begin(), node.import_lines.end());
    node.import_lines.erase(
        std::unique(node.import_lines.begin(), node.import_lines.end()),
        node.import_lines.end());
  }

  std::sort(
      nodes.begin(), nodes.end(),
      [](const FileNode &a, const FileNode &b) { return a.file < b.file; });

  return make_success_response("find_imports",
                               to_json(FindImportsResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
