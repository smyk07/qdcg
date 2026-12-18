#pragma once

#include "core/query_engine.hpp"

#include <nlohmann/json.hpp>

namespace qdcg::core::queries {

nlohmann::ordered_json impact_analysis(const Graph &graph,
                                       const QueryRequest &query);

} // namespace qdcg::core::queries
