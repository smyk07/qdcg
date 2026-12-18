#include "core/queries/find_enclosing_symbol.hpp"

#include "core/queries/common.hpp"

#include <charconv>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct Location {
  std::string path;
  std::uint64_t line;
};

std::optional<Location> parse_location(std::string_view input) {
  const auto colon = input.rfind(':');

  if (colon == std::string_view::npos || colon == 0 ||
      colon + 1 >= input.size())
    return std::nullopt;

  const std::string_view line_text = input.substr(colon + 1);
  std::uint64_t line = 0;
  const auto [ptr, ec] = std::from_chars(
      line_text.data(), line_text.data() + line_text.size(), line);

  if (ec != std::errc{} || ptr != line_text.data() + line_text.size() ||
      line == 0)
    return std::nullopt;

  return Location{
      .path = std::string{input.substr(0, colon)},
      .line = line,
  };
}

bool is_enclosing_kind(NodeKind kind) {
  return kind == NodeKind::Class || kind == NodeKind::Function ||
         kind == NodeKind::Method;
}

bool is_better_candidate(const Node &candidate, const Node &best) {
  const std::uint64_t candidate_span =
      candidate.end_line - candidate.start_line;
  const std::uint64_t best_span = best.end_line - best.start_line;

  if (candidate_span != best_span)
    return candidate_span < best_span;

  if (candidate.start_line != best.start_line)
    return candidate.start_line > best.start_line;

  if (candidate.qualified_name.size() != best.qualified_name.size())
    return candidate.qualified_name.size() > best.qualified_name.size();

  if (candidate.kind != best.kind)
    return candidate.kind == NodeKind::Method ||
           candidate.kind == NodeKind::Function;

  return candidate.qualified_name < best.qualified_name;
}

} // namespace

nlohmann::ordered_json find_enclosing_symbol(const Graph &graph,
                                             const QueryRequest &query) {
  const auto location = parse_location(query.symbol);

  if (!location)
    return make_error_response("find_enclosing_symbol",
                               "expected <path>:<line>");

  const std::string normalized =
      std::filesystem::path(location->path).lexically_normal().generic_string();

  NodeId file_node_id = kInvalidNodeId;

  for (NodeId nid : graph.find_exact(normalized)) {
    const Node *node = graph.node(nid);

    if (node && node->kind == NodeKind::File) {
      file_node_id = nid;
      break;
    }
  }

  if (file_node_id == kInvalidNodeId) {
    for (NodeId nid : resolve_file_candidates(graph, location->path)) {
      const Node *node = graph.node(nid);

      if (node && node->kind == NodeKind::File) {
        file_node_id = nid;
        break;
      }
    }
  }

  if (file_node_id == kInvalidNodeId)
    return make_success_response(
        "find_enclosing_symbol",
        nlohmann::ordered_json{{"nodes", nlohmann::ordered_json::array()}});

  const FileRecord *file = graph.file(file_node_id);

  if (!file)
    return make_success_response(
        "find_enclosing_symbol",
        nlohmann::ordered_json{{"nodes", nlohmann::ordered_json::array()}});

  const Node *best = nullptr;

  for (const Node &node : graph.nodes) {
    if (node.file_id != file->id || !is_enclosing_kind(node.kind))
      continue;

    if (node.start_line == 0 || node.end_line < node.start_line ||
        node.start_line > location->line || node.end_line < location->line)
      continue;

    if (!best || is_better_candidate(node, *best))
      best = &node;
  }

  nlohmann::ordered_json nodes = nlohmann::ordered_json::array();

  if (best) {
    nlohmann::ordered_json item = {
        {"file", file->path},
        {"line", best->start_line},
        {"start_line", best->start_line},
        {"end_line", best->end_line},
        {"name", best->name},
        {"qualified_name", best->qualified_name},
        {"kind", to_json(best->kind)},
        {"visibility", to_json(best->visibility)},
        {"modifiers", to_json(best->modifiers)},
        {"decorators", qdcg::core::queries::to_json(best->decorators)},
    };

    if (auto snippet = get_snippet(file->path, *best, query.context);
        snippet.has_value())
      item["snippet"] = *snippet;

    nodes.push_back(std::move(item));
  }

  return make_success_response(
      "find_enclosing_symbol",
      nlohmann::ordered_json{{"nodes", std::move(nodes)}});
}

} // namespace qdcg::core::queries
