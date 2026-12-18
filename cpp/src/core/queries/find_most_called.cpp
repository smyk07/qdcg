#include "core/queries/find_most_called.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qdcg::core::queries {

namespace {

constexpr std::int64_t kDefaultLimit = 10;

struct CallStats {
  std::uint64_t call_count = 0;
  std::unordered_set<NodeId> callers;
};

struct CalledNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
  std::uint64_t call_count;
  std::uint64_t caller_count;
};

struct FindMostCalledResult {
  std::vector<CalledNode> nodes;
};

nlohmann::ordered_json to_json(const FindMostCalledResult &result) {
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
        {"call_count", node.call_count},
        {"caller_count", node.caller_count},
    });
  }

  return out;
}

std::string normalize_scope_path(std::string_view input) {
  std::string path =
      std::filesystem::path(input).lexically_normal().generic_string();

  while (path.size() > 1 && path.back() == '/')
    path.pop_back();

  return path;
}

} // namespace

nlohmann::ordered_json find_most_called(const Graph &graph,
                                        const QueryRequest &query) {
  if (query.context < 0)
    return make_error_response("find_most_called",
                               "context must be non-negative");

  const std::int64_t requested_limit =
      query.context == 0 ? kDefaultLimit : query.context;

  const std::string normalized_scope = normalize_scope_path(query.symbol);
  const bool global_scope =
      query.symbol.empty() || query.symbol == "*" || normalized_scope == ".";
  std::unordered_set<FileId> scope_file_ids;

  if (!global_scope) {
    const auto add_file = [&](FileId id) {
      if (const FileRecord *file = graph.file(id))
        scope_file_ids.insert(file->id);
    };

    for (NodeId id : graph.find_exact(normalized_scope)) {
      const Node *node = graph.node(id);

      if (node && node->kind == NodeKind::File)
        add_file(node->file_id);
    }

    const std::string directory_prefix = normalized_scope + "/";

    for (const FileRecord &file : graph.files) {
      if (file.path.starts_with(directory_prefix))
        scope_file_ids.insert(file.id);
    }

    if (scope_file_ids.empty()) {
      for (NodeId id : resolve_file_candidates(graph, query.symbol))
        add_file(id);
    }

    if (scope_file_ids.empty()) {
      return make_success_response("find_most_called",
                                   to_json(FindMostCalledResult{}));
    }
  }

  std::unordered_map<NodeId, CallStats> stats;

  for (const Edge &edge : graph.edges) {
    if (edge.kind != EdgeKind::Calls)
      continue;

    if (edge.src == edge.dst)
      continue;

    const Node *target = graph.node(edge.dst);

    if (!target || target->kind == NodeKind::File)
      continue;

    if (!global_scope && !scope_file_ids.contains(target->file_id))
      continue;

    auto &entry = stats[edge.dst];
    entry.call_count++;
    entry.callers.insert(edge.src);
  }

  std::vector<CalledNode> nodes;
  nodes.reserve(stats.size());

  for (const auto &[node_id, entry] : stats) {
    const Node *node = graph.node(node_id);

    if (!node)
      continue;

    const FileRecord *file = graph.file(node->file_id);

    nodes.push_back(CalledNode{
        .file = file ? file->path : "",
        .line = node->start_line,
        .end_line = node->end_line,
        .name = node->name,
        .qualified_name = node->qualified_name,
        .kind = node->kind,
        .visibility = node->visibility,
        .modifiers = node->modifiers,
        .decorators = node->decorators,
        .call_count = entry.call_count,
        .caller_count = entry.callers.size(),
    });
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const CalledNode &a, const CalledNode &b) {
              if (a.call_count != b.call_count)
                return a.call_count > b.call_count;

              if (a.caller_count != b.caller_count)
                return a.caller_count > b.caller_count;

              if (a.qualified_name != b.qualified_name)
                return a.qualified_name < b.qualified_name;

              if (a.file != b.file)
                return a.file < b.file;

              return a.line < b.line;
            });

  const auto limit = static_cast<std::uint64_t>(requested_limit);

  if (limit < static_cast<std::uint64_t>(nodes.size()))
    nodes.resize(static_cast<std::size_t>(limit));

  return make_success_response("find_most_called",
                               to_json(FindMostCalledResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
