#include "core/lang/ts/common.hpp"

namespace qdcg::core::lang::ts {

std::string get_default_snippet(std::string_view source,
                                std::uint64_t start_line,
                                std::uint64_t end_line) {
  if (start_line == 0 || end_line < start_line || source.empty())
    return "";

  std::string result;
  std::uint64_t line_number = 1;
  std::size_t position = 0;

  while (position < source.size() && line_number <= end_line) {
    const std::size_t newline = source.find('\n', position);
    const std::size_t line_end =
        newline == std::string_view::npos ? source.size() : newline;

    if (line_number >= start_line) {
      result.append(source.substr(position, line_end - position));
      result.push_back('\n');
    }

    if (newline == std::string_view::npos)
      break;

    position = newline + 1;
    ++line_number;
  }

  return result;
}

} // namespace qdcg::core::lang::ts
