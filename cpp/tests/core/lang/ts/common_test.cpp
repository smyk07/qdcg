#include "core/lang/ts/common.hpp"

#include <doctest/doctest.h>

using namespace qdcg::core::lang::ts;

TEST_CASE("TS common: get_default_snippet extracts requested lines") {
  const std::string_view source = "line 1\nline 2\nline 3\n";

  CHECK(get_default_snippet(source, 1, 1) == "line 1\n");
  CHECK(get_default_snippet(source, 2, 3) == "line 2\nline 3\n");
  CHECK(get_default_snippet(source, 2, 2) == "line 2\n");
}

TEST_CASE("TS common: get_default_snippet handles last line without newline") {
  const std::string_view source = "a\nb";

  CHECK(get_default_snippet(source, 1, 2) == "a\nb\n");
  CHECK(get_default_snippet(source, 2, 2) == "b\n");
}

TEST_CASE("TS common: get_default_snippet handles invalid ranges") {
  const std::string_view source = "a\nb\n";

  CHECK(get_default_snippet(source, 0, 1).empty());
  CHECK(get_default_snippet(source, 2, 1).empty());
  CHECK(get_default_snippet(source, 3, 4).empty());
  CHECK(get_default_snippet("", 1, 1).empty());
}
