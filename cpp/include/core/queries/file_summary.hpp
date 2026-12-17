#pragma once

#include "core/query_engine.hpp"

#include <nlohmann/json.hpp>

namespace qdcg::core::queries {

nlohmann::ordered_json file_summary(const Graph &graph,
                                    const QueryRequest &query);

} // namespace qdcg::core::queries
