#pragma once

#include "core/graph.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qdcg::core::queries {

nlohmann::json to_json(NodeKind kind);

nlohmann::json to_json(EdgeKind kind);

nlohmann::json to_json(Visibility visibility);

nlohmann::json to_json(const NodeModifiers &modifiers);

nlohmann::ordered_json to_json(const std::vector<Decorator> &decorators);

std::vector<NodeId> resolve_symbol_candidates(const Graph &graph,
                                              std::string_view symbol);

std::vector<NodeId> resolve_file_candidates(const Graph &graph,
                                            std::string_view symbol);

std::optional<std::string> get_snippet(const std::string &file_path,
                                       std::uint64_t start_line,
                                       std::uint64_t end_line,
                                       std::int64_t context);

std::optional<std::string> get_snippet(const std::string &file_path,
                                       const Node &node, std::int64_t context);

std::optional<std::string> get_snippet(const std::string &file_path,
                                       const Edge &edge, std::int64_t context);

nlohmann::ordered_json make_success_response(std::string_view op,
                                             nlohmann::ordered_json results);

nlohmann::ordered_json make_error_response(std::string_view op,
                                           std::string_view error);

} // namespace qdcg::core::queries
