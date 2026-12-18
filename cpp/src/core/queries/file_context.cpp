#include "core/queries/file_context.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct FileContextNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t start_line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
};

struct FileContextResult {
  std::vector<FileContextNode> nodes;
};

nlohmann::ordered_json to_json(const FileContextResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    out["nodes"].push_back({
        {"file", node.file},
        {"line", node.line},
        {"start_line", node.start_line},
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

} // namespace

nlohmann::ordered_json file_context(const Graph &graph,
                                    const QueryRequest &query) {
  const std::string normalized =
      std::filesystem::path(query.symbol).lexically_normal().generic_string();

  NodeId file_node_id = kInvalidNodeId;

  for (NodeId nid : graph.find_exact(normalized)) {
    const Node *node = graph.node(nid);

    if (node && node->kind == NodeKind::File) {
      file_node_id = nid;
      break;
    }
  }

  if (file_node_id == kInvalidNodeId) {
    for (NodeId nid : resolve_file_candidates(graph, query.symbol)) {
      const Node *node = graph.node(nid);

      if (node && node->kind == NodeKind::File) {
        file_node_id = nid;
        break;
      }
    }
  }

  if (file_node_id == kInvalidNodeId) {
    return make_success_response("file_context", to_json(FileContextResult{}));
  }

  const FileRecord *file = graph.file(file_node_id);

  if (!file) {
    return make_success_response("file_context", to_json(FileContextResult{}));
  }

  std::vector<FileContextNode> nodes;

  for (const Node &node : graph.nodes) {
    if (node.file_id != file->id || node.kind == NodeKind::File)
      continue;

    nodes.push_back(FileContextNode{
        .file = file->path,
        .line = node.start_line,
        .start_line = node.start_line,
        .end_line = node.end_line,
        .name = node.name,
        .qualified_name = node.qualified_name,
        .kind = node.kind,
        .visibility = node.visibility,
        .modifiers = node.modifiers,
        .decorators = node.decorators,
    });
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const FileContextNode &a, const FileContextNode &b) {
              return a.start_line < b.start_line;
            });

  return make_success_response("file_context",
                               to_json(FileContextResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
