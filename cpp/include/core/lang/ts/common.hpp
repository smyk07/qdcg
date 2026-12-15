#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace qdcg::core::lang::ts {

std::string get_default_snippet(std::string_view source,
                                std::uint64_t start_line,
                                std::uint64_t end_line);

} // namespace qdcg::core::lang::ts
