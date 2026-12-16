#include "core/queries/common.hpp"

#include <doctest/doctest.h>

#include <nlohmann/json.hpp>

using namespace qdcg::core;

TEST_CASE("queries: NodeKind and EdgeKind JSON values") {
  CHECK(queries::to_json(NodeKind::Class) == "class");
  CHECK(queries::to_json(NodeKind::Method) == "method");
  CHECK(queries::to_json(EdgeKind::Calls) == "calls");
  CHECK(queries::to_json(EdgeKind::Imports) == "imports");
}

TEST_CASE("queries: Visibility and NodeModifiers JSON values") {
  CHECK(queries::to_json(Visibility::Unknown) == "unknown");
  CHECK(queries::to_json(Visibility::Public) == "public");
  CHECK(queries::to_json(Visibility::Protected) == "protected");
  CHECK(queries::to_json(Visibility::Private) == "private");
  CHECK(queries::to_json(Visibility::PackagePrivate) == "package_private");
  CHECK(queries::to_json(Visibility::Internal) == "internal");

  CHECK(queries::to_json(NodeModifiers{}).empty());
  const NodeModifiers all{
      .is_static = true,
      .is_async = true,
      .is_abstract = true,
      .is_override = true,
      .is_overload = true,
  };
  CHECK(queries::to_json(all) ==
        nlohmann::json{"static", "async", "abstract", "override", "overload"});
}

TEST_CASE("queries: success response envelope") {
  auto response = queries::make_success_response(
      "find_def", nlohmann::ordered_json::array());

  CHECK(response["format_version"] == kFormatVersion);
  CHECK(response["op"] == "find_def");
  CHECK(response["status"] == true);
  CHECK(response["results"].is_array());
}

TEST_CASE("queries: error response envelope") {
  auto response =
      queries::make_error_response("unknown", "operation not found");

  CHECK(response["format_version"] == kFormatVersion);
  CHECK(response["op"] == "unknown");
  CHECK(response["status"] == false);
  CHECK(response["error"] == "operation not found");
}
