#include "core/queries/symbol_context.hpp"

#include "core/queries/common.hpp"
#include "core/queries/find_callees.hpp"
#include "core/queries/find_callers.hpp"
#include "core/queries/find_def.hpp"
#include "core/queries/find_importers.hpp"
#include "core/queries/find_imports.hpp"
#include "core/queries/find_overloads.hpp"
#include "core/queries/find_overrides.hpp"
#include "core/queries/find_refs.hpp"
#include "core/queries/find_subclasses.hpp"
#include "core/queries/find_superclasses.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace qdcg::core::queries {

namespace {

nlohmann::ordered_json results_of(const nlohmann::ordered_json &response) {
  if (!response.is_object() || !response.contains("results"))
    return nlohmann::ordered_json::array();

  return response["results"];
}

nlohmann::ordered_json nodes_of(const nlohmann::ordered_json &response) {
  auto results = results_of(response);

  if (results.is_object() && results.contains("nodes") &&
      results["nodes"].is_array())
    return results["nodes"];

  return results;
}

nlohmann::ordered_json
semantic_references(const nlohmann::ordered_json &references) {
  auto out = nlohmann::ordered_json::array();

  if (!references.is_array())
    return out;

  for (const auto &entry : references) {
    if (!entry.is_object() || !entry.contains("references") ||
        !entry["references"].is_array())
      continue;

    auto filtered = nlohmann::ordered_json::array();

    for (const auto &ref : entry["references"]) {
      if (ref.is_object() && ref.value("kind", std::string{}) != "contains")
        filtered.push_back(ref);
    }

    if (filtered.empty())
      continue;

    auto copy = entry;
    copy["references"] = std::move(filtered);
    out.push_back(std::move(copy));
  }

  return out;
}

} // namespace

nlohmann::ordered_json symbol_context(const Graph &graph,
                                      const QueryRequest &query) {
  QueryRequest subquery = query;
  subquery.context = query.context;

  subquery.op = "find_def";
  auto definitions = results_of(find_def(graph, subquery));

  subquery.op = "find_refs";
  auto references = semantic_references(results_of(find_refs(graph, subquery)));

  subquery.op = "find_callers";
  auto callers = nodes_of(find_callers(graph, subquery));

  subquery.op = "find_callees";
  auto callees = nodes_of(find_callees(graph, subquery));

  subquery.op = "find_superclasses";
  auto superclasses = nodes_of(find_superclasses(graph, subquery));

  subquery.op = "find_subclasses";
  auto subclasses = nodes_of(find_subclasses(graph, subquery));

  subquery.op = "find_overrides";
  auto overrides = nodes_of(find_overrides(graph, subquery));

  subquery.op = "find_overloads";
  auto overloads = nodes_of(find_overloads(graph, subquery));

  std::string file_symbol = query.symbol;
  if (definitions.is_array() && !definitions.empty() &&
      definitions[0].contains("file") && definitions[0]["file"].is_string()) {
    file_symbol = definitions[0]["file"].get<std::string>();
  }

  nlohmann::ordered_json imports = nlohmann::ordered_json::array();
  nlohmann::ordered_json importers = nlohmann::ordered_json::array();

  if (!file_symbol.empty()) {
    subquery.op = "find_imports";
    subquery.symbol = file_symbol;
    imports = nodes_of(find_imports(graph, subquery));

    subquery.op = "find_importers";
    importers = nodes_of(find_importers(graph, subquery));
  }

  nlohmann::ordered_json results = {
      {"symbol", query.symbol},
      {"definitions", std::move(definitions)},
      {"references", std::move(references)},
      {"callers", std::move(callers)},
      {"callees", std::move(callees)},
      {"imports", std::move(imports)},
      {"importers", std::move(importers)},
      {"superclasses", std::move(superclasses)},
      {"subclasses", std::move(subclasses)},
      {"overrides", std::move(overrides)},
      {"overloads", std::move(overloads)},
  };

  return make_success_response("symbol_context", std::move(results));
}

} // namespace qdcg::core::queries
