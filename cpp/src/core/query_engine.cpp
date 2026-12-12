#include "core/query_engine.hpp"

#include "core/queries/call_graph.hpp"
#include "core/queries/common.hpp"
#include "core/queries/file_context.hpp"
#include "core/queries/find_def.hpp"
#include "core/queries/find_refs.hpp"

#include <nlohmann/json.hpp>

#include <ranges>
#include <string_view>

namespace qdcg::core {

namespace {

using QueryHandler = nlohmann::ordered_json (*)(const Graph &,
                                                const QueryRequest &);

struct QueryEntry {
  std::string_view op;
  std::string_view description;
  QueryHandler handler;
};

constexpr QueryEntry kQueries[] = {
    {
        "find_def",
        "Find a definition by qualified name, then fuzzy name.",
        &queries::find_def,
    },
    {
        "find_refs",
        "Find incoming references, calls, imports, and inheritance edges.",
        &queries::find_refs,
    },
    {
        "call_graph",
        "Traverse outgoing call edges up to the requested depth.",
        &queries::call_graph,
    },
    {
        "file_context",
        "List extracted symbols in a file, ordered by line.",
        &queries::file_context,
    },
};

} // namespace

nlohmann::ordered_json QueryEngine::exec_query(const QueryRequest &q) const {
  for (const auto &entry : kQueries) {
    if (entry.op == q.op)
      return entry.handler(graph, q);
  }

  return queries::make_error_response(q.op, "operation not found");
}

std::string get_all_queries() {
  return kQueries | std::views::transform([](const QueryEntry &q) {
           return std::string(q.op) + ": " + std::string(q.description);
         }) |
         std::views::join_with('\n') | std::ranges::to<std::string>();
}

} // namespace qdcg::core
