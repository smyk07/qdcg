#include "core/query_engine.hpp"

#include "core/queries/call_graph.hpp"
#include "core/queries/common.hpp"
#include "core/queries/file_context.hpp"
#include "core/queries/file_summary.hpp"
#include "core/queries/find_callees.hpp"
#include "core/queries/find_callers.hpp"
#include "core/queries/find_decorated.hpp"
#include "core/queries/find_def.hpp"
#include "core/queries/find_dependents.hpp"
#include "core/queries/find_enclosing_symbol.hpp"
#include "core/queries/find_importers.hpp"
#include "core/queries/find_imports.hpp"
#include "core/queries/find_most_called.hpp"
#include "core/queries/find_overloads.hpp"
#include "core/queries/find_overrides.hpp"
#include "core/queries/find_refs.hpp"
#include "core/queries/find_subclasses.hpp"
#include "core/queries/find_superclasses.hpp"
#include "core/queries/find_symbols.hpp"
#include "core/queries/impact_analysis.hpp"
#include "core/queries/symbol_context.hpp"

#include <nlohmann/json.hpp>

#include <string>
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
        "find_symbols",
        "Search symbols by name regex.",
        &queries::find_symbols,
    },
    {
        "find_decorated",
        "Find symbols with a decorator name matching a regex.",
        &queries::find_decorated,
    },
    {
        "find_dependents",
        "Traverse incoming dependency edges to find symbols affected by a "
        "change.",
        &queries::find_dependents,
    },
    {
        "find_enclosing_symbol",
        "Find the innermost class, function, or method containing a "
        "file:line location.",
        &queries::find_enclosing_symbol,
    },
    {
        "find_most_called",
        "Rank symbols by incoming calls, optionally scoped to a file or "
        "module.",
        &queries::find_most_called,
    },
    {
        "find_refs",
        "Find incoming references, calls, imports, and inheritance edges.",
        &queries::find_refs,
    },
    {
        "find_callers",
        "Find functions that directly call a symbol.",
        &queries::find_callers,
    },
    {
        "find_callees",
        "Find functions directly called by a symbol.",
        &queries::find_callees,
    },
    {
        "find_importers",
        "Find files that directly import a file or module.",
        &queries::find_importers,
    },
    {
        "find_imports",
        "Find files directly imported by a file or module.",
        &queries::find_imports,
    },
    {
        "find_superclasses",
        "Find the direct superclasses of a class.",
        &queries::find_superclasses,
    },
    {
        "find_subclasses",
        "Find the direct subclasses of a class.",
        &queries::find_subclasses,
    },
    {
        "find_overloads",
        "Find overload declarations and the implementation for a function or "
        "method.",
        &queries::find_overloads,
    },
    {
        "find_overrides",
        "Find ancestor methods overridden by a method.",
        &queries::find_overrides,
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
    {
        "file_summary",
        "Return a compact outline of a file's imports and top-level symbols.",
        &queries::file_summary,
    },
    {
        "symbol_context",
        "Return a compact context bundle for a symbol.",
        &queries::symbol_context,
    },
    {
        "impact_analysis",
        "Summarize direct and transitive impact of changing a symbol, file, "
        "or module.",
        &queries::impact_analysis,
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
  std::string out;

  for (const auto &entry : kQueries) {
    if (!out.empty())
      out.push_back('\n');

    out.append(entry.op);
    out.append(": ");
    out.append(entry.description);
  }

  return out;
}

} // namespace qdcg::core
