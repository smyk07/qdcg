#include "core/queries/common.hpp"

#include <algorithm>
#include <filesystem>
#include <unordered_set>

#include <fstream>
#include <sstream>

namespace qdcg::core::queries {

nlohmann::json to_json(NodeKind k) {
  switch (k) {
  case NodeKind::File:
    return "file";
  case NodeKind::Module:
    return "module";
  case NodeKind::Class:
    return "class";
  case NodeKind::Function:
    return "function";
  case NodeKind::Method:
    return "method";
  case NodeKind::Variable:
    return "variable";
  case NodeKind::Parameter:
    return "parameter";
  case NodeKind::Unspecified:
  default:
    return "unspecified";
  }
}

nlohmann::json to_json(EdgeKind k) {
  switch (k) {
  case EdgeKind::Contains:
    return "contains";
  case EdgeKind::Defines:
    return "defines";
  case EdgeKind::References:
    return "references";
  case EdgeKind::Calls:
    return "calls";
  case EdgeKind::Imports:
    return "imports";
  case EdgeKind::Inherits:
    return "inherits";
  case EdgeKind::Unspecified:
  default:
    return "unspecified";
  }
}

nlohmann::json to_json(Visibility visibility) {
  switch (visibility) {
  case Visibility::Public:
    return "public";
  case Visibility::Protected:
    return "protected";
  case Visibility::Private:
    return "private";
  case Visibility::PackagePrivate:
    return "package_private";
  case Visibility::Internal:
    return "internal";
  case Visibility::Unknown:
  default:
    return "unknown";
  }
}

nlohmann::json to_json(const NodeModifiers &modifiers) {
  nlohmann::json out = nlohmann::json::array();

  if (modifiers.is_static)
    out.push_back("static");
  if (modifiers.is_async)
    out.push_back("async");
  if (modifiers.is_abstract)
    out.push_back("abstract");
  if (modifiers.is_override)
    out.push_back("override");
  if (modifiers.is_overload)
    out.push_back("overload");

  return out;
}

nlohmann::ordered_json to_json(const std::vector<Decorator> &decorators) {
  nlohmann::ordered_json out = nlohmann::ordered_json::array();

  for (const auto &decorator : decorators) {
    out.push_back({
        {"name", decorator.name},
        {"args", decorator.args},
        {"line", decorator.line},
    });
  }

  return out;
}

std::vector<NodeId> resolve_symbol_candidates(const Graph &graph,
                                              std::string_view symbol) {
  std::vector<NodeId> candidates;

  auto exact = graph.find_exact(symbol);
  if (!exact.empty()) {
    candidates.assign(exact.begin(), exact.end());
  } else {
    auto fuzzy = graph.find_fuzzy(symbol);
    candidates.assign(fuzzy.begin(), fuzzy.end());
  }

  return candidates;
}

std::vector<NodeId> resolve_file_candidates(const Graph &graph,
                                            std::string_view symbol) {
  std::vector<NodeId> candidates;
  std::unordered_set<NodeId> seen;

  const auto add_file = [&](NodeId id) {
    const Node *node = graph.node(id);

    if (!node || node->kind != NodeKind::File)
      return;

    if (seen.insert(id).second)
      candidates.push_back(id);
  };

  const std::string normalized =
      std::filesystem::path(symbol).lexically_normal().generic_string();

  for (NodeId id : graph.find_exact(normalized))
    add_file(id);

  if (normalized != symbol) {
    for (NodeId id : graph.find_exact(symbol))
      add_file(id);
  }

  std::string module_path(symbol);
  std::replace(module_path.begin(), module_path.end(), '.', '/');

  if (!module_path.empty()) {
    for (const std::string &path :
         {module_path + ".py", module_path + "/__init__.py"}) {
      for (NodeId id : graph.find_exact(path))
        add_file(id);
    }
  }

  if (candidates.empty()) {
    for (NodeId id : graph.find_fuzzy(symbol))
      add_file(id);
  }

  return candidates;
}

std::optional<std::string> get_snippet(const std::string &file_path,
                                       std::uint64_t start_line,
                                       std::uint64_t end_line,
                                       std::int64_t context) {
  if (context == -1)
    return std::nullopt;

  std::ifstream file(file_path);
  if (!file.is_open())
    return std::nullopt;

  std::vector<std::string> lines;
  std::string line;

  while (std::getline(file, line))
    lines.push_back(line);

  if (start_line == 0 || end_line < start_line || end_line > lines.size())
    return std::nullopt;

  std::uint64_t first = start_line;
  std::uint64_t last = end_line;

  if (context > 0) {
    first = start_line > static_cast<std::uint64_t>(context)
                ? start_line - context
                : 1;

    last = std::min(static_cast<std::uint64_t>(lines.size()),
                    end_line + static_cast<std::uint64_t>(context));
  }

  std::ostringstream result;

  for (std::uint64_t i = first; i <= last; ++i)
    result << lines[i - 1] << '\n';

  return result.str();
}

std::optional<std::string> get_snippet(const std::string &file_path,
                                       const Node &node, std::int64_t context) {
  if (context == -1)
    return std::nullopt;

  if (context == 0 && !node.default_snippet.empty())
    return node.default_snippet;

  return get_snippet(file_path, node.start_line, node.end_line, context);
}

std::optional<std::string> get_snippet(const std::string &file_path,
                                       const Edge &edge, std::int64_t context) {
  if (context == -1)
    return std::nullopt;

  if (context == 0 && !edge.default_snippet.empty())
    return edge.default_snippet;

  if (edge.location.line == 0)
    return std::nullopt;

  return get_snippet(file_path, edge.location.line, edge.location.line,
                     context);
}

nlohmann::ordered_json make_success_response(std::string_view op,
                                             nlohmann::ordered_json results) {
  return {
      {"format_version", kFormatVersion},
      {"op", op},
      {"status", true},
      {"results", std::move(results)},
  };
}

nlohmann::ordered_json make_error_response(std::string_view op,
                                           std::string_view error) {
  return {
      {"format_version", kFormatVersion},
      {"op", op},
      {"status", false},
      {"error", error},
  };
}

} // namespace qdcg::core::queries
