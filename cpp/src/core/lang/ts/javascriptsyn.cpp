#include "core/errors.hpp"
#include "core/lang/ts/common.hpp"
#include "core/lang/ts/cursor.hpp"
#include "core/lang/ts/javascripttsextractor.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <tree_sitter/api.h>
extern "C" const TSLanguage *tree_sitter_javascript(void);

namespace qdcg::core::lang::ts {

namespace {

std::string trimmed_text(TSNode node, std::string_view source) {
  std::string_view text = node_text(node, source);

  while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                           text.front() == '\r' || text.front() == '\n'))
    text.remove_prefix(1);

  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n'))
    text.remove_suffix(1);

  return std::string(text);
}

std::string string_literal_value(TSNode node, std::string_view source) {
  if (ts_node_is_null(node))
    return {};

  const TSNode fragment = find_first_of_type(node, "string_fragment");

  if (!ts_node_is_null(fragment))
    return std::string(node_text(fragment, source));

  std::string text = trimmed_text(node, source);

  if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') ||
                           (text.front() == '\'' && text.back() == '\'') ||
                           (text.front() == '`' && text.back() == '`')))
    text = text.substr(1, text.size() - 2);

  return text;
}

struct AssignedScope {
  std::string name;
  NodeKind kind = NodeKind::Function;
  bool is_static = false;
  bool is_async = false;
  Visibility visibility = Visibility::Unknown;
  std::optional<std::string> owner_prefix = std::nullopt;
  std::vector<Decorator> decorators{};
};

using AssignedScopes = std::unordered_map<std::uint32_t, AssignedScope>;
using LocalDefinitions = std::unordered_map<std::uint32_t, NodeId>;

bool has_direct_token(TSNode node, std::string_view type) {
  const std::uint32_t count = ts_node_child_count(node);

  for (std::uint32_t i = 0; i < count; ++i) {
    if (std::string_view(ts_node_type(ts_node_child(node, i))) == type)
      return true;
  }

  return false;
}

std::optional<std::string> static_property_name(TSNode node,
                                                std::string_view source) {
  if (ts_node_is_null(node))
    return std::nullopt;

  const std::string_view type = ts_node_type(node);

  if (type == "property_identifier" || type == "private_property_identifier" ||
      type == "number")
    return trimmed_text(node, source);

  if (type == "string")
    return string_literal_value(node, source);

  if (type == "computed_property_name") {
    const std::uint32_t count = ts_node_child_count(node);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(node, i);

      if (ts_node_is_named(child))
        return static_property_name(child, source);
    }
  }

  return std::nullopt;
}

std::optional<std::string> member_expression_text(TSNode node,
                                                  std::string_view source) {
  if (ts_node_is_null(node))
    return std::nullopt;

  const std::string_view type = ts_node_type(node);

  if (type == "identifier" || type == "this" || type == "super")
    return trimmed_text(node, source);

  if (type == "member_expression") {
    const TSNode object = child_by_field(node, "object");
    const TSNode property = child_by_field(node, "property");

    if (ts_node_is_null(object) || ts_node_is_null(property))
      return std::nullopt;

    const auto object_text = member_expression_text(object, source);
    const auto property_text = static_property_name(property, source);

    if (!object_text || !property_text || property_text->empty())
      return std::nullopt;

    return *object_text + "." + *property_text;
  }

  if (type == "subscript_expression") {
    const TSNode object = child_by_field(node, "object");
    const TSNode index = child_by_field(node, "index");

    if (ts_node_is_null(object) || ts_node_is_null(index))
      return std::nullopt;

    const auto object_text = member_expression_text(object, source);
    const auto property_text = static_property_name(index, source);

    if (!object_text || !property_text || property_text->empty())
      return std::nullopt;

    return *object_text + "." + *property_text;
  }

  return std::nullopt;
}

TSNode unwrap_js_expression(TSNode expression) {
  if (ts_node_is_null(expression))
    return {};

  while (true) {
    const std::string_view type = ts_node_type(expression);

    if (type != "parenthesized_expression" && type != "await_expression")
      return expression;

    TSNode child{};
    const std::uint32_t count = ts_node_child_count(expression);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode candidate = ts_node_child(expression, i);

      if (ts_node_is_named(candidate)) {
        child = candidate;
        break;
      }
    }

    if (ts_node_is_null(child))
      return expression;

    expression = child;
  }
}

std::optional<std::string> expression_target(TSNode expression,
                                             std::string_view source,
                                             bool &is_call,
                                             bool *is_new = nullptr) {
  if (ts_node_is_null(expression))
    return std::nullopt;

  expression = unwrap_js_expression(expression);

  if (ts_node_is_null(expression))
    return std::nullopt;

  const std::string_view type = ts_node_type(expression);

  if (type == "new_expression" || type == "call_expression") {
    const char *field = type == "new_expression" ? "constructor" : "function";
    const TSNode callee = child_by_field(expression, field);

    if (ts_node_is_null(callee))
      return std::nullopt;

    auto target = member_expression_text(callee, source);

    if (!target || target->empty())
      return std::nullopt;

    is_call = true;

    if (is_new)
      *is_new = type == "new_expression";

    return target;
  }

  if (type == "identifier" || type == "member_expression" || type == "this" ||
      type == "super") {
    auto target = member_expression_text(expression, source);

    if (!target || target->empty())
      return std::nullopt;

    is_call = false;
    return target;
  }

  return std::nullopt;
}

bool build_expression_chain(TSNode expression, std::string_view source,
                            std::vector<RawExpressionStep> &steps) {
  expression = unwrap_js_expression(expression);

  if (ts_node_is_null(expression))
    return false;

  const std::string_view type = ts_node_type(expression);

  if (type == "identifier" || type == "this" || type == "super") {
    const std::string name = trimmed_text(expression, source);

    if (name.empty())
      return false;

    steps.push_back(
        {.kind = RawExpressionStep::Kind::Base, .name = name, .is_new = false});
    return true;
  }

  if (type == "member_expression" || type == "subscript_expression") {
    const TSNode object = child_by_field(expression, "object");
    const TSNode property = type == "member_expression"
                                ? child_by_field(expression, "property")
                                : child_by_field(expression, "index");

    if (!build_expression_chain(object, source, steps))
      return false;

    auto name = static_property_name(property, source);

    if (!name || name->empty())
      return false;

    steps.push_back({.kind = RawExpressionStep::Kind::Member,
                     .name = std::move(*name),
                     .is_new = false});
    return true;
  }

  if (type == "call_expression" || type == "new_expression") {
    const bool is_new = type == "new_expression";
    TSNode callee =
        child_by_field(expression, is_new ? "constructor" : "function");

    if (!build_expression_chain(callee, source, steps))
      return false;

    steps.push_back(
        {.kind = RawExpressionStep::Kind::Call, .name = {}, .is_new = is_new});
    return true;
  }

  return false;
}

struct RequireExpression {
  std::string module;
  std::string member;
  bool derived = false;
  TSNode require_node{};
};

std::optional<RequireExpression> parse_require_call(TSNode expression,
                                                    std::string_view source) {
  if (ts_node_is_null(expression))
    return std::nullopt;

  expression = unwrap_js_expression(expression);

  if (ts_node_is_null(expression) ||
      ts_node_type(expression) != std::string_view("call_expression"))
    return std::nullopt;

  const TSNode function =
      unwrap_js_expression(child_by_field(expression, "function"));

  if (ts_node_is_null(function) ||
      ts_node_type(function) != std::string_view("identifier") ||
      trimmed_text(function, source) != "require")
    return std::nullopt;

  const TSNode arguments = child_by_field(expression, "arguments");

  if (ts_node_is_null(arguments))
    return std::nullopt;

  TSNode first_argument{};
  const std::uint32_t count = ts_node_child_count(arguments);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(arguments, i);

    if (!ts_node_is_named(child) ||
        ts_node_type(child) == std::string_view("comment"))
      continue;

    if (!ts_node_is_null(first_argument))
      return std::nullopt;

    first_argument = child;
  }

  if (ts_node_is_null(first_argument))
    return std::nullopt;

  std::string module = string_literal_value(first_argument, source);

  if (module.empty())
    return std::nullopt;

  return RequireExpression{
      .module = std::move(module),
      .member = {},
      .derived = false,
      .require_node = expression,
  };
}

std::optional<RequireExpression>
parse_require_expression(TSNode expression, std::string_view source) {
  if (ts_node_is_null(expression))
    return std::nullopt;

  expression = unwrap_js_expression(expression);

  if (auto direct = parse_require_call(expression, source))
    return direct;

  const std::string_view type = ts_node_type(expression);

  if (type == "member_expression") {
    const TSNode object =
        unwrap_js_expression(child_by_field(expression, "object"));
    const TSNode property = child_by_field(expression, "property");

    if (ts_node_is_null(object) || ts_node_is_null(property))
      return std::nullopt;

    auto required = parse_require_call(object, source);

    if (!required)
      return std::nullopt;

    required->member = trimmed_text(property, source);
    return required;
  }

  if (type == "call_expression") {
    TSNode function =
        unwrap_js_expression(child_by_field(expression, "function"));

    if (ts_node_is_null(function))
      return std::nullopt;

    if (auto required = parse_require_call(function, source)) {
      required->derived = true;
      return required;
    }

    if (ts_node_type(function) == std::string_view("member_expression")) {
      const TSNode object =
          unwrap_js_expression(child_by_field(function, "object"));

      if (auto required = parse_require_call(object, source)) {
        required->derived = true;
        return required;
      }
    }
  }

  return std::nullopt;
}

struct ExportAssignmentTarget {
  enum class Kind {
    None,
    ModuleExports,
    ExportsMember,
  };

  Kind kind = Kind::None;
  std::string member = {};
};

ExportAssignmentTarget parse_export_assignment_target(TSNode left,
                                                      std::string_view source) {
  left = unwrap_js_expression(left);

  if (ts_node_is_null(left) ||
      (ts_node_type(left) != std::string_view("member_expression") &&
       ts_node_type(left) != std::string_view("subscript_expression")))
    return {};

  const TSNode object = unwrap_js_expression(child_by_field(left, "object"));
  const TSNode property =
      ts_node_type(left) == std::string_view("member_expression")
          ? child_by_field(left, "property")
          : child_by_field(left, "index");

  if (ts_node_is_null(object) || ts_node_is_null(property))
    return {};

  auto property_name = static_property_name(property, source);

  if (!property_name || property_name->empty())
    return {};

  const std::string object_text = trimmed_text(object, source);
  const std::string &property_text = *property_name;

  if (object_text == "module" && property_text == "exports")
    return {.kind = ExportAssignmentTarget::Kind::ModuleExports, .member = {}};

  if (object_text == "exports" || object_text == "module.exports")
    return {
        .kind = ExportAssignmentTarget::Kind::ExportsMember,
        .member = property_text,
    };

  return {};
}

struct MethodAssignmentOwner {
  enum class Kind {
    None,
    Object,
    Prototype,
  };

  Kind kind = Kind::None;
  std::string owner;
  std::string method;
};

MethodAssignmentOwner parse_method_assignment_owner(TSNode left,
                                                    std::string_view source) {
  left = unwrap_js_expression(left);

  if (ts_node_is_null(left) ||
      (ts_node_type(left) != std::string_view("member_expression") &&
       ts_node_type(left) != std::string_view("subscript_expression")))
    return {};

  const TSNode property =
      ts_node_type(left) == std::string_view("member_expression")
          ? child_by_field(left, "property")
          : child_by_field(left, "index");
  auto property_name = static_property_name(property, source);

  if (!property_name || property_name->empty() || *property_name == "prototype")
    return {};

  const std::string method = *property_name;
  const TSNode object = unwrap_js_expression(child_by_field(left, "object"));

  if (ts_node_is_null(object))
    return {};

  if (ts_node_type(object) == std::string_view("identifier")) {
    const std::string owner = trimmed_text(object, source);

    if (owner.empty() || owner == "exports" || owner == "module" ||
        owner == "this" || owner == "super")
      return {};

    return {
        .kind = MethodAssignmentOwner::Kind::Object,
        .owner = owner,
        .method = method,
    };
  }

  if (ts_node_type(object) == std::string_view("member_expression") ||
      ts_node_type(object) == std::string_view("subscript_expression")) {
    const std::string object_text =
        member_expression_text(object, source).value_or("");

    const std::string_view suffix = ".prototype";

    if (object_text.size() <= suffix.size() || !object_text.ends_with(suffix))
      return {};

    const std::string owner =
        object_text.substr(0, object_text.size() - suffix.size());

    if (owner.empty() || owner == "exports" || owner == "module")
      return {};

    return {
        .kind = MethodAssignmentOwner::Kind::Prototype,
        .owner = owner,
        .method = method,
    };
  }

  return {};
}

std::optional<std::string> pattern_alias_name(TSNode pattern,
                                              std::string_view source) {
  if (ts_node_is_null(pattern))
    return std::nullopt;

  pattern = unwrap_js_expression(pattern);

  const std::string_view type = ts_node_type(pattern);

  if (type == "identifier" || type == "shorthand_property_identifier_pattern")
    return trimmed_text(pattern, source);

  if (type == "assignment_pattern" || type == "object_assignment_pattern")
    return pattern_alias_name(child_by_field(pattern, "left"), source);

  if (type == "rest_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        return pattern_alias_name(child, source);
    }
  }

  if (type == "pair_pattern")
    return pattern_alias_name(child_by_field(pattern, "value"), source);

  return std::nullopt;
}

void collect_require_destructure(
    TSNode pattern, std::string_view source,
    std::vector<std::pair<std::string, std::string>> &out) {
  pattern = unwrap_js_expression(pattern);

  if (ts_node_is_null(pattern) ||
      ts_node_type(pattern) != std::string_view("object_pattern"))
    return;

  const std::uint32_t count = ts_node_child_count(pattern);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(pattern, i);

    if (!ts_node_is_named(child))
      continue;

    const std::string_view type = ts_node_type(child);

    if (type == "shorthand_property_identifier_pattern" ||
        type == "object_assignment_pattern") {
      auto local = pattern_alias_name(child, source);

      if (local)
        out.emplace_back(*local, *local);
      continue;
    }

    if (type == "pair_pattern") {
      const TSNode key = child_by_field(child, "key");

      if (ts_node_is_null(key))
        continue;

      const std::string imported =
          std::string_view(ts_node_type(key)) == "string"
              ? string_literal_value(key, source)
              : trimmed_text(key, source);
      auto local = pattern_alias_name(child_by_field(child, "value"), source);

      if (!imported.empty() && local)
        out.emplace_back(imported, *local);
    }
  }
}

RawContainerLiteral parse_container_literal(TSNode expression,
                                            std::string_view source);

RawCallArgument collect_object_argument(TSNode object,
                                        std::string_view source) {
  RawCallArgument argument;
  const std::uint32_t count = ts_node_child_count(object);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode member = ts_node_child(object, i);

    if (!ts_node_is_named(member))
      continue;

    const std::string_view member_type = ts_node_type(member);

    if (member_type == "pair") {
      const TSNode key = child_by_field(member, "key");
      const TSNode value = child_by_field(member, "value");

      if (ts_node_is_null(key) || ts_node_is_null(value))
        continue;

      std::string name = std::string_view(ts_node_type(key)) == "string"
                             ? string_literal_value(key, source)
                             : trimmed_text(key, source);

      if (name.empty())
        continue;

      bool is_call = false;
      bool is_new = false;
      auto target = expression_target(value, source, is_call, &is_new);
      RawContainerLiteral container = parse_container_literal(value, source);

      if ((!target || target->empty()) &&
          container.kind == RawContainerKind::None)
        continue;

      argument.properties.push_back({
          .name = std::move(name),
          .target = target ? std::move(*target) : std::string{},
          .is_call = is_call,
          .is_new = is_new,
          .container =
              container.kind == RawContainerKind::None
                  ? nullptr
                  : std::make_shared<RawContainerLiteral>(std::move(container)),
      });
      continue;
    }

    if (member_type == "shorthand_property_identifier") {
      const std::string name = trimmed_text(member, source);

      if (!name.empty()) {
        argument.properties.push_back({
            .name = name,
            .target = name,
            .is_call = false,
            .is_new = false,
        });
      }
    }
  }

  return argument;
}

std::vector<RawCallArgument> collect_call_arguments(TSNode call_or_new,
                                                    std::string_view source) {
  std::vector<RawCallArgument> out;
  const TSNode arguments = child_by_field(call_or_new, "arguments");

  if (ts_node_is_null(arguments))
    return out;

  const std::uint32_t count = ts_node_child_count(arguments);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(arguments, i);

    if (!ts_node_is_named(child) ||
        ts_node_type(child) == std::string_view("comment"))
      continue;

    if (ts_node_type(child) == std::string_view("spread_element")) {
      TSNode expression{};

      for (std::uint32_t j = 0; j < ts_node_child_count(child); ++j) {
        const TSNode part = ts_node_child(child, j);

        if (ts_node_is_named(part)) {
          expression = part;
          break;
        }
      }

      if (ts_node_is_null(expression)) {
        out.push_back({.is_spread = true});
        continue;
      }

      bool is_call = false;
      bool is_new = false;
      auto target = expression_target(expression, source, is_call, &is_new);
      RawContainerLiteral container =
          parse_container_literal(expression, source);
      std::vector<RawExpressionStep> chain;
      build_expression_chain(expression, source, chain);
      out.push_back({
          .target = target ? std::move(*target) : std::string{},
          .is_call = is_call,
          .is_new = is_new,
          .properties = {},
          .keyword = {},
          .container = std::move(container),
          .is_spread = true,
          .chain = std::move(chain),
      });
      continue;
    }

    if (ts_node_type(child) == std::string_view("object")) {
      RawCallArgument argument = collect_object_argument(child, source);
      argument.container = parse_container_literal(child, source);
      out.push_back(std::move(argument));
      continue;
    }

    bool is_call = false;
    bool is_new = false;
    auto target = expression_target(child, source, is_call, &is_new);
    RawContainerLiteral container = parse_container_literal(child, source);
    std::vector<RawExpressionStep> chain;
    build_expression_chain(child, source, chain);

    if ((!target || target->empty()) &&
        container.kind == RawContainerKind::None && chain.empty()) {
      out.push_back({});
      continue;
    }

    out.push_back({
        .target = target ? std::move(*target) : std::string{},
        .is_call = is_call,
        .is_new = is_new,
        .properties = {},
        .keyword = {},
        .container = std::move(container),
        .chain = std::move(chain),
    });
  }

  return out;
}

RawContainerLiteral parse_container_literal(TSNode expression,
                                            std::string_view source) {
  expression = unwrap_js_expression(expression);

  if (ts_node_is_null(expression))
    return {};

  const std::string_view type = ts_node_type(expression);

  if (type == "array") {
    RawContainerLiteral literal;
    literal.kind = RawContainerKind::Array;
    const std::uint32_t count = ts_node_child_count(expression);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(expression, i);

      if (!ts_node_is_named(child))
        continue;

      if (ts_node_type(child) == std::string_view("spread_element")) {
        for (std::uint32_t j = 0; j < ts_node_child_count(child); ++j) {
          const TSNode part = ts_node_child(child, j);

          if (!ts_node_is_named(part))
            continue;

          bool spread_call = false;
          bool spread_new = false;
          auto spread_target =
              expression_target(part, source, spread_call, &spread_new);

          if (spread_target && !spread_target->empty() &&
              literal.spread_source.empty())
            literal.spread_source = *spread_target;
          break;
        }

        continue;
      }

      bool is_call = false;
      bool is_new = false;
      auto target = expression_target(child, source, is_call, &is_new);

      if (target && !target->empty()) {
        literal.properties.push_back({
            .name = {},
            .target = std::move(*target),
            .is_call = is_call,
            .is_new = is_new,
        });
      }
    }

    if (!literal.properties.empty()) {
      literal.element_target = literal.properties.front().target;
      literal.element_is_call = literal.properties.front().is_call;
      literal.element_is_new = literal.properties.front().is_new;
    }

    return literal;
  }

  if (type == "object") {
    RawContainerLiteral literal;
    literal.kind = RawContainerKind::Object;
    const std::uint32_t count = ts_node_child_count(expression);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode member = ts_node_child(expression, i);

      if (!ts_node_is_named(member))
        continue;

      const std::string_view member_type = ts_node_type(member);

      if (member_type == "spread_element") {
        for (std::uint32_t j = 0; j < ts_node_child_count(member); ++j) {
          const TSNode part = ts_node_child(member, j);

          if (!ts_node_is_named(part))
            continue;

          bool spread_call = false;
          bool spread_new = false;
          auto spread_target =
              expression_target(part, source, spread_call, &spread_new);

          if (spread_target && !spread_target->empty() &&
              literal.spread_source.empty())
            literal.spread_source = *spread_target;
          break;
        }

        continue;
      }

      if (member_type == "pair") {
        const TSNode key = child_by_field(member, "key");
        const TSNode value = child_by_field(member, "value");
        auto name = static_property_name(key, source);

        if (!name || ts_node_is_null(value))
          continue;

        bool is_call = false;
        bool is_new = false;
        auto target = expression_target(value, source, is_call, &is_new);
        RawContainerLiteral container = parse_container_literal(value, source);

        if ((target && !target->empty()) ||
            container.kind != RawContainerKind::None) {
          literal.properties.push_back({
              .name = std::move(*name),
              .target = target ? std::move(*target) : std::string{},
              .is_call = is_call,
              .is_new = is_new,
              .container = container.kind == RawContainerKind::None
                               ? nullptr
                               : std::make_shared<RawContainerLiteral>(
                                     std::move(container)),
          });
        }
      } else if (member_type == "shorthand_property_identifier") {
        const std::string name = trimmed_text(member, source);

        if (!name.empty()) {
          literal.properties.push_back({
              .name = name,
              .target = name,
              .is_call = false,
              .is_new = false,
          });
        }
      }
    }

    return literal;
  }

  if (type == "new_expression") {
    const TSNode constructor = child_by_field(expression, "constructor");
    auto constructor_name = member_expression_text(constructor, source);

    if (!constructor_name ||
        (*constructor_name != "Map" && *constructor_name != "Set"))
      return {};

    RawContainerLiteral literal;
    literal.kind = *constructor_name == "Set" ? RawContainerKind::Set
                                              : RawContainerKind::Map;
    const TSNode arguments = child_by_field(expression, "arguments");

    if (ts_node_is_null(arguments))
      return literal;

    std::vector<TSNode> values;
    const std::uint32_t count = ts_node_child_count(arguments);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(arguments, i);

      if (ts_node_is_named(child))
        values.push_back(child);
    }

    if (values.empty())
      return literal;

    if (literal.kind == RawContainerKind::Set &&
        ts_node_type(values[0]) == std::string_view("array")) {
      auto elements = parse_container_literal(values[0], source);

      if (!elements.properties.empty()) {
        literal.element_target = elements.properties.front().target;
        literal.element_is_call = elements.properties.front().is_call;
        literal.element_is_new = elements.properties.front().is_new;
      } else if (!elements.spread_source.empty()) {
        literal.spread_source = elements.spread_source;
      }
    } else if (literal.kind == RawContainerKind::Map &&
               ts_node_type(values[0]) == std::string_view("array")) {
      const std::uint32_t outer_count = ts_node_child_count(values[0]);

      for (std::uint32_t i = 0; i < outer_count; ++i) {
        const TSNode entry = ts_node_child(values[0], i);

        if (!ts_node_is_named(entry) ||
            ts_node_type(entry) != std::string_view("array"))
          continue;

        std::vector<TSNode> pair;
        const std::uint32_t pair_count = ts_node_child_count(entry);

        for (std::uint32_t j = 0; j < pair_count; ++j) {
          const TSNode part = ts_node_child(entry, j);

          if (ts_node_is_named(part))
            pair.push_back(part);
        }

        if (pair.size() >= 2) {
          bool is_call = false;
          bool is_new = false;
          auto target = expression_target(pair[1], source, is_call, &is_new);

          if (target && !target->empty()) {
            literal.element_target = std::move(*target);
            literal.element_is_call = is_call;
            literal.element_is_new = is_new;
            break;
          }
        }
      }
    }

    return literal;
  }

  return {};
}

struct DestructureEntry {
  TSNode name_node{};
  std::string property;
  std::int32_t index = -1;
  bool rest = false;
};

void collect_destructure_entries(TSNode pattern, std::string_view source,
                                 std::vector<DestructureEntry> &out,
                                 std::string forced_property = {}) {
  if (ts_node_is_null(pattern) || !ts_node_is_named(pattern))
    return;

  const std::string_view type = ts_node_type(pattern);

  if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
    if (!trimmed_text(pattern, source).empty()) {
      out.push_back({
          .name_node = pattern,
          .property = std::move(forced_property),
          .index = -1,
          .rest = false,
      });
    }

    return;
  }

  if (type == "assignment_pattern") {
    collect_destructure_entries(child_by_field(pattern, "left"), source, out,
                                std::move(forced_property));
    return;
  }

  if (type == "rest_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (!ts_node_is_named(child))
        continue;

      const std::size_t before = out.size();
      collect_destructure_entries(child, source, out,
                                  std::move(forced_property));

      for (std::size_t j = before; j < out.size(); ++j)
        out[j].rest = true;
    }

    return;
  }

  if (type == "object_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode member = ts_node_child(pattern, i);

      if (!ts_node_is_named(member))
        continue;

      const std::string_view member_type = ts_node_type(member);

      if (member_type == "shorthand_property_identifier_pattern") {
        const std::string name = trimmed_text(member, source);
        out.push_back({
            .name_node = member,
            .property = name,
            .index = -1,
            .rest = false,
        });
      } else if (member_type == "object_assignment_pattern") {
        const TSNode left = child_by_field(member, "left");

        if (!ts_node_is_null(left))
          collect_destructure_entries(left, source, out);
      } else if (member_type == "pair_pattern") {
        const TSNode key = child_by_field(member, "key");
        const TSNode value = child_by_field(member, "value");
        auto name = static_property_name(key, source);

        if (!name || ts_node_is_null(value))
          continue;

        collect_destructure_entries(value, source, out, std::move(*name));
      } else if (member_type == "rest_pattern") {
        const std::size_t before = out.size();
        collect_destructure_entries(member, source, out);

        for (std::size_t j = before; j < out.size(); ++j)
          out[j].rest = true;
      }
    }

    return;
  }

  if (type == "array_pattern") {
    std::int32_t index = 0;
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode member = ts_node_child(pattern, i);

      if (!ts_node_is_named(member))
        continue;

      if (ts_node_type(member) == std::string_view("rest_pattern")) {
        const std::size_t before = out.size();
        collect_destructure_entries(member, source, out);

        for (std::size_t j = before; j < out.size(); ++j) {
          out[j].index = index;
          out[j].rest = true;
        }
      } else {
        const std::size_t before = out.size();
        collect_destructure_entries(member, source, out);

        for (std::size_t j = before; j < out.size(); ++j)
          out[j].index = index;
        ++index;
      }
    }
  }
}

std::string js_decorator_base_name(TSNode decorator, std::string_view source) {
  std::string text = trimmed_text(decorator, source);

  if (!text.empty() && text.front() == '@')
    text.erase(text.begin());

  while (!text.empty() &&
         std::isspace(static_cast<unsigned char>(text.front())))
    text.erase(text.begin());

  if (const auto paren = text.find('('); paren != std::string::npos)
    text.resize(paren);

  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
    text.pop_back();

  return text;
}

std::vector<Decorator> extract_js_decorators(TSNode node,
                                             std::string_view source) {
  std::vector<Decorator> decorators;
  const std::uint32_t count = ts_node_child_count(node);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(node, i);

    if (!ts_node_is_named(child) ||
        ts_node_type(child) != std::string_view("decorator"))
      continue;

    Decorator decorator{
        .name = js_decorator_base_name(child, source),
        .args = {},
        .line = node_start_line(child),
    };

    std::string raw = trimmed_text(child, source);
    const auto open = raw.find('(');
    const auto close = raw.rfind(')');

    if (open != std::string::npos && close != std::string::npos && close > open)
      decorator.args = raw.substr(open + 1, close - open - 1);

    decorators.push_back(std::move(decorator));
  }

  return decorators;
}

struct DefinePropertyFact {
  std::string receiver;
  std::string property;
  std::string target;
  bool is_call = false;
  bool is_new = false;
};

std::optional<DefinePropertyFact>
parse_define_property(TSNode call, std::string_view source) {
  const TSNode function = child_by_field(call, "function");

  if (ts_node_is_null(function))
    return std::nullopt;

  auto function_target = member_expression_text(function, source);

  if (!function_target || *function_target != "Object.defineProperty")
    return std::nullopt;

  const TSNode arguments = child_by_field(call, "arguments");

  if (ts_node_is_null(arguments))
    return std::nullopt;

  std::vector<TSNode> values;

  const std::uint32_t count = ts_node_child_count(arguments);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(arguments, i);

    if (ts_node_is_named(child) &&
        ts_node_type(child) != std::string_view("comment"))
      values.push_back(child);
  }

  if (values.size() < 3)
    return std::nullopt;

  bool receiver_call = false;
  bool receiver_new = false;
  auto receiver =
      expression_target(values[0], source, receiver_call, &receiver_new);

  if (!receiver || receiver->empty())
    return std::nullopt;

  const std::string property = string_literal_value(values[1], source);

  if (property.empty() || ts_node_type(values[2]) != std::string_view("object"))
    return std::nullopt;

  TSNode descriptor = values[2];
  const std::uint32_t descriptor_count = ts_node_child_count(descriptor);

  for (std::uint32_t i = 0; i < descriptor_count; ++i) {
    const TSNode member = ts_node_child(descriptor, i);

    if (!ts_node_is_named(member) ||
        ts_node_type(member) != std::string_view("pair"))
      continue;

    const TSNode key = child_by_field(member, "key");
    const TSNode value = child_by_field(member, "value");

    if (ts_node_is_null(key) || ts_node_is_null(value) ||
        std::string_view(ts_node_type(key)) != "property_identifier" ||
        trimmed_text(key, source) != "value")
      continue;

    bool is_call = false;
    bool is_new = false;
    auto target = expression_target(value, source, is_call, &is_new);

    if (!target || target->empty())
      return std::nullopt;

    return DefinePropertyFact{
        .receiver = std::move(*receiver),
        .property = property,
        .target = std::move(*target),
        .is_call = is_call,
        .is_new = is_new,
    };
  }

  return std::nullopt;
}

void append_raw_import(SynResult &res, std::string module, std::string name,
                       std::string alias, bool is_reexport,
                       TSNode location_node, std::string_view source,
                       bool is_cjs = false) {
  const EdgeLocation location = edge_location(location_node);
  res.imports.push_back({
      .src_local = kInvalidNodeId,
      .module = std::move(module),
      .name = std::move(name),
      .alias = std::move(alias),
      .level = 0,
      .is_from = true,
      .is_reexport = is_reexport,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
      .is_cjs = is_cjs,
  });
}

std::string scope_ancestor_name(TSNode node, std::string_view source,
                                const AssignedScopes &assigned) {
  const std::string_view type = ts_node_type(node);

  if (type == "arrow_function" || type == "function_expression" ||
      type == "generator_function" || type == "class" || type == "object") {
    if (auto it = assigned.find(ts_node_start_byte(node)); it != assigned.end())
      return it->second.name;
  }

  if (type == "function_declaration" ||
      type == "generator_function_declaration" || type == "class_declaration" ||
      type == "function_expression" || type == "generator_function" ||
      type == "class") {
    const TSNode name = child_by_field(node, "name");

    if (!ts_node_is_null(name))
      return trimmed_text(name, source);
  }

  if (type == "method_definition") {
    const TSNode name = child_by_field(node, "name");

    if (!ts_node_is_null(name) &&
        std::string_view(ts_node_type(name)) != "computed_property_name")
      return trimmed_text(name, source);
  }

  return {};
}

std::string qualify(std::string_view prefix, std::string_view name) {
  if (prefix.empty())
    return std::string(name);

  std::string out(prefix);
  out += '.';
  out += name;
  return out;
}

std::string scope_prefix(TSNode span_node, std::string_view source,
                         std::string_view module,
                         const AssignedScopes &assigned) {
  std::vector<TSNode> ancestors;
  TSNode parent = ts_node_parent(span_node);

  while (!ts_node_is_null(parent)) {
    ancestors.push_back(parent);
    parent = ts_node_parent(parent);
  }

  std::string qualified(module);

  for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
    const TSNode ancestor = *it;

    if (auto pending = assigned.find(ts_node_start_byte(ancestor));
        pending != assigned.end() && pending->second.owner_prefix) {
      qualified =
          pending->second.name.empty()
              ? *pending->second.owner_prefix
              : qualify(*pending->second.owner_prefix, pending->second.name);
      continue;
    }

    const std::string name = scope_ancestor_name(ancestor, source, assigned);

    if (!name.empty())
      qualified = qualify(qualified, name);
  }

  return qualified;
}

Node make_node(TSNode span_node, std::string_view name, NodeKind kind,
               std::string_view source, std::string_view prefix) {
  const std::uint64_t start_line = node_start_line(span_node);
  const std::uint64_t end_line = node_end_line(span_node);

  Node node{
      .kind = kind,
      .name = std::string(name),
      .qualified_name = qualify(prefix, name),
      .file_id = kInvalidNodeId,
      .start_line = start_line,
      .end_line = end_line,
      .default_snippet = get_default_snippet(source, start_line, end_line),
  };

  if (!name.empty() && name.front() == '#')
    node.visibility = Visibility::Private;

  return node;
}

Node make_node(TSNode span_node, TSNode name_node, NodeKind kind,
               std::string_view source, std::string_view prefix) {
  return make_node(span_node, trimmed_text(name_node, source), kind, source,
                   prefix);
}

void collect_pattern_names(TSNode pattern, std::string_view source,
                           std::vector<TSNode> &out) {
  if (ts_node_is_null(pattern) || !ts_node_is_named(pattern))
    return;

  const std::string_view type = ts_node_type(pattern);

  if (type == "identifier" || type == "shorthand_property_identifier_pattern") {
    if (!trimmed_text(pattern, source).empty())
      out.push_back(pattern);
    return;
  }

  if (type == "member_expression" || type == "computed_property_name")
    return;

  if (type == "pair_pattern") {
    collect_pattern_names(child_by_field(pattern, "value"), source, out);
    return;
  }

  if (type == "assignment_pattern" || type == "rest_pattern" ||
      type == "object_assignment_pattern") {
    const TSNode left = child_by_field(pattern, "left");

    if (!ts_node_is_null(left)) {
      collect_pattern_names(left, source, out);
      return;
    }

    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        collect_pattern_names(child, source, out);
    }

    return;
  }

  if (type == "object_pattern" || type == "array_pattern") {
    const std::uint32_t count = ts_node_child_count(pattern);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(pattern, i);

      if (ts_node_is_named(child))
        collect_pattern_names(child, source, out);
    }
  }
}

void mark_tree_identifiers(TSNode root,
                           std::unordered_set<std::uint32_t> &binding_names) {
  walk_preorder(root, [&](TSNode n) {
    if (ts_node_is_named(n) &&
        ts_node_type(n) == std::string_view("identifier"))
      binding_names.insert(ts_node_start_byte(n));

    return true;
  });
}

NodeId nearest_local_definition(TSNode n, const LocalDefinitions &local_defs) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == std::string_view("program"))
      return kInvalidNodeId;

    if (auto it = local_defs.find(ts_node_start_byte(parent));
        it != local_defs.end())
      return it->second;

    parent = ts_node_parent(parent);
  }

  return kInvalidNodeId;
}

std::pair<std::uint64_t, std::uint64_t> binding_scope_lines(TSNode node) {
  bool is_var = false;

  if (ts_node_type(node) == std::string_view("variable_declarator")) {
    TSNode parent = ts_node_parent(node);

    if (!ts_node_is_null(parent) &&
        ts_node_type(parent) == std::string_view("variable_declaration"))
      is_var = true;
  }

  TSNode current = node;

  while (!ts_node_is_null(current)) {
    const std::string_view type = ts_node_type(current);

    if (type == "statement_block") {
      if (!is_var)
        return {node_start_line(current), node_end_line(current)};

      const TSNode parent = ts_node_parent(current);

      if (!ts_node_is_null(parent)) {
        const std::string_view parent_type = ts_node_type(parent);

        if (parent_type == "function_declaration" ||
            parent_type == "function_expression" ||
            parent_type == "arrow_function" ||
            parent_type == "generator_function_declaration" ||
            parent_type == "generator_function" ||
            parent_type == "method_definition")
          return {node_start_line(current), node_end_line(current)};
      }
    } else if (!is_var &&
               (type == "for_statement" || type == "for_in_statement" ||
                type == "switch_body")) {
      return {node_start_line(current), node_end_line(current)};
    }

    if (type == "program")
      break;

    current = ts_node_parent(current);
  }

  return {0, 0};
}

std::pair<std::uint64_t, std::uint64_t> binding_scope_bytes(TSNode node) {
  bool is_var = false;

  if (ts_node_type(node) == std::string_view("variable_declarator")) {
    TSNode parent = ts_node_parent(node);

    if (!ts_node_is_null(parent) &&
        ts_node_type(parent) == std::string_view("variable_declaration"))
      is_var = true;
  }

  TSNode current = node;

  while (!ts_node_is_null(current)) {
    const std::string_view type = ts_node_type(current);

    if (type == "statement_block") {
      if (!is_var)
        return {ts_node_start_byte(current), ts_node_end_byte(current)};

      const TSNode parent = ts_node_parent(current);

      if (!ts_node_is_null(parent)) {
        const std::string_view parent_type = ts_node_type(parent);

        if (parent_type == "function_declaration" ||
            parent_type == "function_expression" ||
            parent_type == "arrow_function" ||
            parent_type == "generator_function_declaration" ||
            parent_type == "generator_function" ||
            parent_type == "method_definition")
          return {ts_node_start_byte(current), ts_node_end_byte(current)};
      }
    } else if (!is_var &&
               (type == "for_statement" || type == "for_in_statement" ||
                type == "switch_body")) {
      return {ts_node_start_byte(current), ts_node_end_byte(current)};
    }

    if (type == "program")
      break;

    current = ts_node_parent(current);
  }

  return {0, 0};
}

std::pair<std::uint64_t, std::uint64_t>
assignment_scope_lines(const SynResult &res, NodeId scope,
                       std::string_view name) {
  for (const RawBinding &binding : res.bindings) {
    if (binding.scope_local == scope && binding.name == name &&
        (binding.scope_start_line != 0 || binding.scope_end_line != 0))
      return {binding.scope_start_line, binding.scope_end_line};
  }

  return {0, 0};
}

std::pair<std::uint64_t, std::uint64_t>
assignment_scope_bytes(const SynResult &res, NodeId scope,
                       std::string_view name) {
  for (const RawBinding &binding : res.bindings) {
    if (binding.scope_local == scope && binding.name == name &&
        (binding.scope_start_byte != 0 || binding.scope_end_byte != 0))
      return {binding.scope_start_byte, binding.scope_end_byte};
  }

  return {0, 0};
}

AssignedScope *find_assigned(AssignedScopes &assigned, TSNode node) {
  auto it = assigned.find(ts_node_start_byte(node));
  return it == assigned.end() ? nullptr : &it->second;
}

NodeModifiers function_modifiers(TSNode node, std::string_view source) {
  NodeModifiers modifiers;
  modifiers.is_async = has_direct_token(node, "async");
  (void)source;
  return modifiers;
}

NodeModifiers method_modifiers(TSNode node) {
  NodeModifiers modifiers;
  modifiers.is_static = has_direct_token(node, "static");
  modifiers.is_async = has_direct_token(node, "async");
  return modifiers;
}

void collect_parameter_properties(
    TSNode pattern, std::string_view source,
    std::unordered_map<std::uint32_t, std::string> &properties) {
  if (ts_node_is_null(pattern) || !ts_node_is_named(pattern))
    return;

  const std::string_view type = ts_node_type(pattern);

  if (type == "assignment_pattern") {
    collect_parameter_properties(child_by_field(pattern, "left"), source,
                                 properties);
    return;
  }

  if (type != "object_pattern")
    return;

  const std::uint32_t count = ts_node_child_count(pattern);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode member = ts_node_child(pattern, i);

    if (!ts_node_is_named(member))
      continue;

    const std::string_view member_type = ts_node_type(member);

    if (member_type == "shorthand_property_identifier_pattern") {
      const std::string name = trimmed_text(member, source);

      if (!name.empty())
        properties[ts_node_start_byte(member)] = name;

      continue;
    }

    if (member_type == "object_assignment_pattern") {
      const TSNode left = child_by_field(member, "left");

      if (!ts_node_is_null(left) &&
          ts_node_type(left) ==
              std::string_view("shorthand_property_identifier_pattern")) {
        const std::string name = trimmed_text(left, source);

        if (!name.empty())
          properties[ts_node_start_byte(left)] = name;
      }

      continue;
    }

    if (member_type == "pair_pattern") {
      const TSNode key = child_by_field(member, "key");
      const TSNode value = child_by_field(member, "value");

      if (ts_node_is_null(key) || ts_node_is_null(value))
        continue;

      const std::string name = std::string_view(ts_node_type(key)) == "string"
                                   ? string_literal_value(key, source)
                                   : trimmed_text(key, source);

      if (name.empty())
        continue;

      std::vector<TSNode> names;
      collect_pattern_names(value, source, names);

      for (TSNode name_node : names)
        properties[ts_node_start_byte(name_node)] = name;
    }
  }
}

void append_parameter_nodes(TSNode function_node, NodeId function_local,
                            std::string_view function_prefix,
                            std::string_view source, SynResult &res,
                            std::unordered_set<std::uint32_t> &binding_names) {
  TSNode params = child_by_field(function_node, "parameters");

  std::vector<TSNode> parameter_spans;

  if (!ts_node_is_null(params)) {
    const std::uint32_t count = ts_node_child_count(params);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(params, i);

      if (ts_node_is_named(child))
        parameter_spans.push_back(child);
    }
  } else {
    const TSNode single = child_by_field(function_node, "parameter");

    if (!ts_node_is_null(single))
      parameter_spans.push_back(single);
  }

  std::uint32_t parameter_index = 0;

  for (TSNode param : parameter_spans) {
    std::vector<TSNode> names;
    collect_pattern_names(param, source, names);

    std::unordered_map<std::uint32_t, std::string> properties;
    collect_parameter_properties(param, source, properties);

    for (TSNode name_node : names) {
      binding_names.insert(ts_node_start_byte(name_node));
      Node node = make_node(param, name_node, NodeKind::Parameter, source,
                            function_prefix);
      const std::string parameter_qname = node.qualified_name;
      res.nodes.push_back(std::move(node));
      res.parameter_bindings.push_back({
          .function_local = function_local,
          .parameter_qname = parameter_qname,
          .index = parameter_index,
          .property = properties.contains(ts_node_start_byte(name_node))
                          ? properties[ts_node_start_byte(name_node)]
                          : std::string{},
          .is_rest = ts_node_type(param) == std::string_view("rest_pattern"),
      });
    }

    ++parameter_index;
  }
}

void append_import_facts(TSNode n, std::string_view source, SynResult &res) {
  const TSNode source_node = child_by_field(n, "source");
  const std::string module = string_literal_value(source_node, source);

  if (module.empty())
    return;

  const EdgeLocation location = edge_location(n);
  const std::string snippet =
      get_default_snippet(source, location.line, location.line);

  auto add_import = [&](std::string name, std::string alias, bool is_reexport) {
    res.imports.push_back({
        .src_local = kInvalidNodeId,
        .module = module,
        .name = std::move(name),
        .alias = std::move(alias),
        .level = 0,
        .is_from = true,
        .is_reexport = is_reexport,
        .location = location,
        .default_snippet = snippet,
    });
  };

  if (ts_node_type(n) == std::string_view("import_statement")) {
    bool found_clause = false;
    std::uint32_t clause_count = 0;

    walk_preorder(n, [&](TSNode child) {
      if (ts_node_is_named(child) &&
          ts_node_type(child) == std::string_view("import_clause"))
        ++clause_count;

      return true;
    });

    if (clause_count == 0) {
      add_import({}, {}, false);
      return;
    }

    const std::uint32_t count = ts_node_child_count(n);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(n, i);

      if (!ts_node_is_named(child) ||
          ts_node_type(child) != std::string_view("import_clause"))
        continue;

      found_clause = true;

      const std::uint32_t clause_children = ts_node_child_count(child);

      for (std::uint32_t j = 0; j < clause_children; ++j) {
        const TSNode part = ts_node_child(child, j);

        if (!ts_node_is_named(part))
          continue;

        const std::string_view part_type = ts_node_type(part);

        if (part_type == "identifier") {
          add_import("default", trimmed_text(part, source), false);
        } else if (part_type == "namespace_import") {
          TSNode alias = find_first_of_type(part, "identifier");

          if (!ts_node_is_null(alias))
            add_import("*", trimmed_text(alias, source), false);
        } else if (part_type == "named_imports") {
          const std::uint32_t spec_count = ts_node_child_count(part);

          for (std::uint32_t k = 0; k < spec_count; ++k) {
            const TSNode spec = ts_node_child(part, k);

            if (!ts_node_is_named(spec) ||
                ts_node_type(spec) != std::string_view("import_specifier"))
              continue;

            const TSNode name = child_by_field(spec, "name");
            const TSNode alias = child_by_field(spec, "alias");

            if (ts_node_is_null(name))
              continue;

            add_import(trimmed_text(name, source),
                       ts_node_is_null(alias) ? std::string{}
                                              : trimmed_text(alias, source),
                       false);
          }
        }
      }
    }

    if (!found_clause)
      add_import({}, {}, false);

    return;
  }

  if (ts_node_type(n) != std::string_view("export_statement"))
    return;

  const TSNode source_field = child_by_field(n, "source");

  if (ts_node_is_null(source_field))
    return;

  TSNode export_clause{};
  TSNode namespace_export{};

  const std::uint32_t count = ts_node_child_count(n);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(n, i);

    if (!ts_node_is_named(child))
      continue;

    const std::string_view type = ts_node_type(child);

    if (type == "export_clause")
      export_clause = child;
    else if (type == "namespace_export")
      namespace_export = child;
  }

  if (!ts_node_is_null(namespace_export)) {
    TSNode name = find_first_of_type(namespace_export, "identifier");
    add_import(
        "*", ts_node_is_null(name) ? std::string{} : trimmed_text(name, source),
        true);
    return;
  }

  if (ts_node_is_null(export_clause)) {
    add_import("*", {}, true);
    return;
  }

  bool added = false;
  const std::uint32_t clause_count = ts_node_child_count(export_clause);

  for (std::uint32_t i = 0; i < clause_count; ++i) {
    const TSNode spec = ts_node_child(export_clause, i);

    if (!ts_node_is_named(spec) ||
        ts_node_type(spec) != std::string_view("export_specifier"))
      continue;

    const TSNode name = child_by_field(spec, "name");
    const TSNode alias = child_by_field(spec, "alias");

    if (ts_node_is_null(name))
      continue;

    add_import(trimmed_text(name, source),
               ts_node_is_null(alias) ? std::string{}
                                      : trimmed_text(alias, source),
               true);
    added = true;
  }

  if (!added)
    add_import({}, {}, true);
}

void append_inherit_refs(TSNode class_node, NodeId class_local,
                         std::string_view source, SynResult &res) {
  const TSNode heritage = find_first_of_type(class_node, "class_heritage");

  if (ts_node_is_null(heritage))
    return;

  TSNode expression{};
  const std::uint32_t count = ts_node_child_count(heritage);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(heritage, i);

    if (ts_node_is_named(child)) {
      expression = child;
      break;
    }
  }

  if (ts_node_is_null(expression))
    return;

  auto target = member_expression_text(expression, source);

  if (!target || target->empty())
    return;

  const EdgeLocation location = edge_location(expression);
  res.unresolved_refs.push_back({
      .src_local = class_local,
      .target = std::move(*target),
      .kind = EdgeKind::Inherits,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
      .byte_offset = ts_node_start_byte(expression),
  });
}

void append_call_ref(TSNode call_or_new, std::string_view source,
                     const LocalDefinitions &local_defs, SynResult &res) {
  const bool is_new =
      ts_node_type(call_or_new) == std::string_view("new_expression");
  TSNode callee =
      child_by_field(call_or_new, is_new ? "constructor" : "function");

  if (ts_node_is_null(callee))
    return;

  auto target = member_expression_text(callee, source);
  std::vector<RawExpressionStep> chain;
  build_expression_chain(call_or_new, source, chain);

  if ((!target || target->empty()) && chain.empty())
    return;

  if (!target || target->empty())
    target = trimmed_text(callee, source);

  const EdgeLocation location = edge_location(call_or_new);
  res.unresolved_refs.push_back({
      .src_local = nearest_local_definition(call_or_new, local_defs),
      .target = std::move(*target),
      .kind = EdgeKind::Calls,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
      .byte_offset = ts_node_start_byte(call_or_new),
      .call_arguments = collect_call_arguments(call_or_new, source),
      .chain = std::move(chain),
  });
}

bool is_inside_type(TSNode n, std::string_view type) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == type)
      return true;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_call_or_new_callee(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent))
    return false;

  const std::string_view type = ts_node_type(parent);

  if (type == "call_expression")
    return ts_node_eq(child_by_field(parent, "function"), n);

  if (type == "new_expression")
    return ts_node_eq(child_by_field(parent, "constructor"), n);

  return false;
}

bool is_inside_class_heritage(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == std::string_view("class_heritage"))
      return true;

    if (ts_node_type(parent) == std::string_view("class_declaration") ||
        ts_node_type(parent) == std::string_view("class") ||
        ts_node_type(parent) == std::string_view("method_definition") ||
        ts_node_type(parent) == std::string_view("function_declaration") ||
        ts_node_type(parent) == std::string_view("arrow_function"))
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_jsx_tag_name(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "jsx_opening_element" || type == "jsx_closing_element" ||
        type == "jsx_self_closing_element") {
      const TSNode name = child_by_field(parent, "name");

      return !ts_node_is_null(name) &&
             ts_node_start_byte(n) >= ts_node_start_byte(name) &&
             ts_node_end_byte(n) <= ts_node_end_byte(name);
    }

    if (type == "jsx_expression" || type == "statement_block" ||
        type == "program")
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_inside_export_specifier(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "export_clause" || type == "namespace_export")
      return true;

    if (type == "program" || type == "statement_block")
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_assignment_target(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    const std::string_view type = ts_node_type(parent);

    if (type == "assignment_expression" ||
        type == "augmented_assignment_expression") {
      const TSNode left = child_by_field(parent, "left");

      return !ts_node_is_null(left) &&
             ts_node_start_byte(n) >= ts_node_start_byte(left) &&
             ts_node_end_byte(n) <= ts_node_end_byte(left);
    }

    if (type == "variable_declarator" || type == "formal_parameters" ||
        type == "statement_block" || type == "program")
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_nested_member(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent) ||
      ts_node_type(parent) != std::string_view("member_expression"))
    return false;

  return ts_node_eq(child_by_field(parent, "object"), n);
}

bool is_component_name(std::string_view name) {
  if (name.empty())
    return false;

  const unsigned char first = static_cast<unsigned char>(name.front());
  return first >= 'A' && first <= 'Z';
}

void append_jsx_refs(TSNode root, std::string_view source,
                     const LocalDefinitions &local_defs, SynResult &res) {
  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view type = ts_node_type(n);

    if (type != "jsx_opening_element" && type != "jsx_self_closing_element")
      return true;

    const TSNode name = child_by_field(n, "name");

    if (ts_node_is_null(name))
      return true;

    std::optional<std::string> target;

    if (ts_node_type(name) == std::string_view("identifier")) {
      std::string view = trimmed_text(name, source);

      if (is_component_name(view))
        target = std::move(view);
    } else if (ts_node_type(name) == std::string_view("member_expression")) {
      target = member_expression_text(name, source);
    }

    if (!target || target->empty())
      return true;

    const EdgeLocation location = edge_location(name);
    res.unresolved_refs.push_back({
        .src_local = nearest_local_definition(n, local_defs),
        .target = std::move(*target),
        .kind = EdgeKind::References,
        .location = location,
        .default_snippet =
            get_default_snippet(source, location.line, location.line),
        .byte_offset = ts_node_start_byte(name),
    });

    return true;
  });
}

void append_reference_refs(
    TSNode root, std::string_view source, const LocalDefinitions &local_defs,
    const std::unordered_set<std::uint32_t> &binding_names, SynResult &res) {
  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view type = ts_node_type(n);
    const bool identifier = type == "identifier";
    const bool member = type == "member_expression";

    if (!identifier && !member)
      return true;

    if (is_inside_type(n, "import_statement") ||
        is_inside_type(n, "formal_parameters") ||
        is_inside_type(n, "catch_clause") || is_inside_export_specifier(n) ||
        is_inside_class_heritage(n) || is_jsx_tag_name(n) ||
        is_assignment_target(n))
      return true;

    if (identifier) {
      if (binding_names.contains(ts_node_start_byte(n)) ||
          is_inside_type(n, "member_expression") || is_call_or_new_callee(n))
        return true;
    } else {
      if (is_nested_member(n) || is_call_or_new_callee(n))
        return true;

      const TSNode object = child_by_field(n, "object");
      const TSNode property = child_by_field(n, "property");

      if (ts_node_is_null(object) || ts_node_is_null(property))
        return true;

      if (ts_node_type(property) == std::string_view("computed_property_name"))
        return true;

      const std::string_view object_type = ts_node_type(object);

      if (object_type == "call_expression" ||
          object_type == "subscript_expression")
        return true;
    }

    std::optional<std::string> target;

    if (member)
      target = member_expression_text(n, source);
    else
      target = trimmed_text(n, source);

    if (!target || target->empty())
      return true;

    const EdgeLocation location = edge_location(n);
    res.unresolved_refs.push_back({
        .src_local = nearest_local_definition(n, local_defs),
        .target = std::move(*target),
        .kind = EdgeKind::References,
        .location = location,
        .default_snippet =
            get_default_snippet(source, location.line, location.line),
        .byte_offset = ts_node_start_byte(n),
    });

    return true;
  });
}

NodeId assignment_binding_scope(TSNode assignment, std::string_view name,
                                const LocalDefinitions &local_defs,
                                const SynResult &res) {
  NodeId nearest = kInvalidNodeId;
  TSNode parent = ts_node_parent(assignment);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == std::string_view("program"))
      break;

    if (auto it = local_defs.find(ts_node_start_byte(parent));
        it != local_defs.end()) {
      if (nearest == kInvalidNodeId)
        nearest = it->second;

      if (it->second < res.nodes.size()) {
        const Node &scope = res.nodes[it->second];
        const std::string candidate = qualify(scope.qualified_name, name);

        for (const Node &node : res.nodes) {
          if (node.qualified_name == candidate &&
              (node.kind == NodeKind::Variable ||
               node.kind == NodeKind::Parameter ||
               node.kind == NodeKind::Function || node.kind == NodeKind::Class))
            return it->second;
        }
      }
    }

    parent = ts_node_parent(parent);
  }

  return nearest;
}

NodeId find_local_node_by_qname(const std::vector<Node> &nodes,
                                std::string_view qualified_name) {
  for (NodeId i = 0; i < nodes.size(); ++i) {
    if (nodes[i].qualified_name == qualified_name)
      return i;
  }

  return kInvalidNodeId;
}

void append_local_edges(SynResult &res) {
  std::unordered_map<std::string, NodeId> definitions;

  for (NodeId i = 0; i < res.nodes.size(); ++i) {
    const Node &n = res.nodes[i];

    if (n.kind == NodeKind::Class || n.kind == NodeKind::Function ||
        n.kind == NodeKind::Method || n.kind == NodeKind::Variable)
      definitions.try_emplace(n.qualified_name, i);
  }

  for (NodeId i = 0; i < res.nodes.size(); ++i) {
    const Node &n = res.nodes[i];
    const auto dot = n.qualified_name.rfind('.');

    if (dot == std::string::npos)
      continue;

    auto parent = definitions.find(n.qualified_name.substr(0, dot));

    if (parent != definitions.end() && parent->second != i) {
      res.local_edges.push_back({
          .src_local = parent->second,
          .dst_local = i,
          .kind = EdgeKind::Contains,
      });
    }
  }
}

} // namespace

std::string JavaScriptTSExtractor::module_name(
    const std::filesystem::path &abs_path) const {
  auto rel = std::filesystem::relative(abs_path, repo_root());
  std::string s = rel.generic_string();

  if (s.ends_with(".jsx"))
    s.resize(s.size() - 4);
  else if (s.ends_with(".js"))
    s.resize(s.size() - 3);

  std::replace(s.begin(), s.end(), '/', '.');

  return s;
}

SynResult
JavaScriptTSExtractor::extract_syn(const std::filesystem::path &abs_path) {
  SynResult res;

  std::ifstream in(abs_path, std::ios::binary);

  if (!in)
    throw errors::extraction_error("cannot open " + abs_path.string());

  std::string source((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());

  thread_local TSParser *parser = [] {
    TSParser *p = ts_parser_new();
    ts_parser_set_language(p, tree_sitter_javascript());
    return p;
  }();

  res.tstree.reset(
      ts_parser_parse_string(parser, nullptr, source.c_str(),
                             static_cast<std::uint32_t>(source.size())));

  if (!res.tstree)
    throw errors::extraction_error("parse failed for " + abs_path.string());

  TSNode root = ts_tree_root_node(res.tstree.get());

  if (ts_node_has_error(root))
    throw errors::extraction_error("syntax errors in " + abs_path.string());

  const std::string module = module_name(abs_path);
  AssignedScopes assigned;
  LocalDefinitions local_defs;
  std::unordered_set<std::uint32_t> binding_names;
  std::unordered_set<std::uint32_t> handled_require_calls;

  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view type = ts_node_type(n);

    if (type == "class_declaration" || type == "class") {
      std::optional<std::string> name;
      TSNode name_node = child_by_field(n, "name");

      if (const AssignedScope *pending = find_assigned(assigned, n);
          pending && !pending->name.empty()) {
        name = pending->name;
      } else if (!ts_node_is_null(name_node)) {
        name = trimmed_text(name_node, source);
      }

      if (!name || name->empty())
        return true;

      const AssignedScope *pending = find_assigned(assigned, n);
      const std::string prefix =
          pending && pending->owner_prefix
              ? *pending->owner_prefix
              : scope_prefix(n, source, module, assigned);
      const NodeId local = res.nodes.size();
      Node node = make_node(n, *name, NodeKind::Class, source, prefix);
      node.decorators = extract_js_decorators(n, source);
      if (TSNode parent = ts_node_parent(n);
          !ts_node_is_null(parent) &&
          ts_node_type(parent) == std::string_view("export_statement")) {
        auto extra = extract_js_decorators(parent, source);
        node.decorators.insert(node.decorators.end(),
                               std::make_move_iterator(extra.begin()),
                               std::make_move_iterator(extra.end()));
      }
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);

      if (!ts_node_is_null(name_node))
        binding_names.insert(ts_node_start_byte(name_node));

      append_inherit_refs(n, local, source, res);
    }

    else if (type == "function_declaration" ||
             type == "generator_function_declaration") {
      TSNode name_node = child_by_field(n, "name");

      if (ts_node_is_null(name_node))
        return true;

      std::string name = trimmed_text(name_node, source);

      if (name.empty())
        return true;

      const std::string prefix = scope_prefix(n, source, module, assigned);
      const NodeId local = res.nodes.size();
      Node node = make_node(n, name, NodeKind::Function, source, prefix);
      node.modifiers = function_modifiers(n, source);
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);
      binding_names.insert(ts_node_start_byte(name_node));

      append_parameter_nodes(n, local, qualify(prefix, name), source, res,
                             binding_names);
    }

    else if (type == "function_expression" || type == "generator_function" ||
             type == "arrow_function") {
      const AssignedScope *pending = find_assigned(assigned, n);
      TSNode own_name = child_by_field(n, "name");
      std::string name;
      NodeKind kind = NodeKind::Function;
      bool is_static = false;
      bool is_async = false;
      Visibility visibility = Visibility::Unknown;

      if (pending) {
        name = pending->name;
        kind = pending->kind;
        is_static = pending->is_static;
        is_async = pending->is_async;
        visibility = pending->visibility;
      } else if (!ts_node_is_null(own_name)) {
        name = trimmed_text(own_name, source);
      }

      if (name.empty())
        return true;

      const std::string prefix =
          pending && pending->owner_prefix
              ? *pending->owner_prefix
              : scope_prefix(n, source, module, assigned);
      const NodeId local = res.nodes.size();
      Node node = make_node(n, name, kind, source, prefix);
      node.modifiers = function_modifiers(n, source);
      node.modifiers.is_static = node.modifiers.is_static || is_static;
      node.modifiers.is_async = node.modifiers.is_async || is_async;
      if (visibility != Visibility::Unknown)
        node.visibility = visibility;
      if (pending)
        node.decorators = pending->decorators;
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);

      if (!ts_node_is_null(own_name))
        binding_names.insert(ts_node_start_byte(own_name));

      if (type == "arrow_function")
        res.arrow_functions.push_back(local);

      if (!ts_node_is_null(own_name)) {
        const std::string self_name = trimmed_text(own_name, source);

        if (!self_name.empty()) {
          const TSNode body = child_by_field(n, "body");
          const std::uint64_t self_start = ts_node_is_null(body)
                                               ? ts_node_start_byte(n)
                                               : ts_node_start_byte(body);
          const std::uint64_t self_end = ts_node_is_null(body)
                                             ? ts_node_end_byte(n)
                                             : ts_node_end_byte(body);
          const EdgeLocation self_location = edge_location(n);

          res.bindings.push_back({
              .scope_local = local,
              .scope_start_line = node_start_line(n),
              .scope_end_line = node_end_line(n),
              .scope_start_byte = self_start,
              .scope_end_byte = self_end,
              .node_local = local,
              .self_local = local,
              .name = self_name,
              .target = {},
              .is_call = false,
              .is_new = false,
              .location = self_location,
              .default_snippet = get_default_snippet(source, self_location.line,
                                                     self_location.line),
          });
        }
      }

      append_parameter_nodes(n, local, qualify(prefix, name), source, res,
                             binding_names);

      if (type == "arrow_function") {
        const TSNode body = child_by_field(n, "body");

        if (!ts_node_is_null(body) &&
            ts_node_type(body) != std::string_view("statement_block")) {
          bool is_call = false;
          bool is_new = false;
          auto target = expression_target(body, source, is_call, &is_new);
          RawContainerLiteral container = parse_container_literal(body, source);
          std::vector<RawExpressionStep> chain;
          build_expression_chain(body, source, chain);

          if ((target && !target->empty()) ||
              container.kind != RawContainerKind::None || !chain.empty()) {
            res.return_types.push_back({
                .node_local = local,
                .target = target ? std::move(*target) : std::string{},
                .is_call = is_call,
                .is_new = is_new,
                .is_annotation = false,
                .container = std::move(container),
                .chain = std::move(chain),
            });
          }
        }
      }
    }

    else if (type == "method_definition") {
      TSNode name_node = child_by_field(n, "name");

      if (ts_node_is_null(name_node))
        return true;

      auto property = static_property_name(name_node, source);

      if (!property || property->empty())
        return true;

      const std::string name = *property;

      const TSNode parent = ts_node_parent(n);
      bool has_named_container = false;

      if (!ts_node_is_null(parent)) {
        const std::string_view parent_type = ts_node_type(parent);

        if (parent_type == "class_body") {
          const TSNode class_node = ts_node_parent(parent);
          has_named_container =
              !ts_node_is_null(class_node) &&
              !scope_ancestor_name(class_node, source, assigned).empty();
        } else if (parent_type == "object") {
          has_named_container = find_assigned(assigned, parent) != nullptr;
        }
      }

      if (!has_named_container)
        return true;

      const std::string prefix = scope_prefix(n, source, module, assigned);
      Node node = make_node(n, name, NodeKind::Method, source, prefix);
      node.modifiers = method_modifiers(n);
      node.decorators = extract_js_decorators(n, source);
      const NodeId local = res.nodes.size();
      res.nodes.push_back(std::move(node));
      local_defs.emplace(ts_node_start_byte(n), local);
      binding_names.insert(ts_node_start_byte(name_node));

      append_parameter_nodes(n, local, qualify(prefix, name), source, res,
                             binding_names);
    }

    else if (type == "field_definition") {
      TSNode property = child_by_field(n, "property");

      if (ts_node_is_null(property))
        return true;

      auto property_name = static_property_name(property, source);

      if (!property_name || property_name->empty())
        return true;

      const std::string name = *property_name;
      const TSNode value = child_by_field(n, "value");
      const TSNode parent = ts_node_parent(n);

      if (!ts_node_is_null(parent) &&
          ts_node_type(parent) == std::string_view("class_body")) {
        const TSNode class_node = ts_node_parent(parent);

        if (ts_node_is_null(class_node) ||
            scope_ancestor_name(class_node, source, assigned).empty())
          return true;
      }

      if (!ts_node_is_null(value)) {
        const std::string_view value_type = ts_node_type(value);

        if (value_type == "arrow_function" ||
            value_type == "function_expression" ||
            value_type == "generator_function") {
          AssignedScope pending{
              .name = name,
              .kind = NodeKind::Method,
              .is_static = has_direct_token(n, "static"),
              .is_async = has_direct_token(n, "async") ||
                          has_direct_token(value, "async"),
              .visibility = name.starts_with('#') ? Visibility::Private
                                                  : Visibility::Unknown,
              .owner_prefix = {},
              .decorators = extract_js_decorators(n, source),
          };
          assigned.insert_or_assign(ts_node_start_byte(value),
                                    std::move(pending));
          return true;
        }
      }

      const std::string prefix = scope_prefix(n, source, module, assigned);
      Node node = make_node(n, name, NodeKind::Variable, source, prefix);
      node.modifiers.is_static = has_direct_token(n, "static");
      node.decorators = extract_js_decorators(n, source);
      const NodeId local = res.nodes.size();
      res.nodes.push_back(std::move(node));
      binding_names.insert(ts_node_start_byte(property));

      bool is_call = false;
      bool is_new = false;
      if (auto target = expression_target(value, source, is_call, &is_new)) {
        const NodeId scope = nearest_local_definition(n, local_defs);
        res.bindings.push_back({
            .scope_local = scope == local ? kInvalidNodeId : scope,
            .scope_start_line = binding_scope_lines(n).first,
            .scope_end_line = binding_scope_lines(n).second,
            .scope_start_byte = binding_scope_bytes(n).first,
            .scope_end_byte = binding_scope_bytes(n).second,
            .node_local = local,
            .name = name,
            .target = std::move(*target),
            .is_call = is_call,
            .is_new = is_new,
            .location = edge_location(value),
            .default_snippet = get_default_snippet(
                source, node_start_line(value), node_start_line(value)),
        });
      }
    }

    else if (type == "variable_declarator") {
      TSNode target = child_by_field(n, "name");
      TSNode value = child_by_field(n, "value");

      if (ts_node_is_null(target))
        return true;

      std::vector<TSNode> names;
      collect_pattern_names(target, source, names);

      for (TSNode name_node : names)
        binding_names.insert(ts_node_start_byte(name_node));

      const bool simple =
          ts_node_type(target) == std::string_view("identifier");
      const std::string_view value_type =
          ts_node_is_null(value) ? std::string_view{} : ts_node_type(value);

      if (!ts_node_is_null(value)) {
        if (auto required = parse_require_expression(value, source)) {
          handled_require_calls.insert(
              ts_node_start_byte(required->require_node));

          if (!required->derived) {
            if (simple) {
              const std::string imported =
                  required->member.empty() ? "default" : required->member;
              append_raw_import(res, required->module, imported,
                                trimmed_text(target, source), false,
                                required->require_node, source, true);
            } else if (ts_node_type(target) ==
                       std::string_view("object_pattern")) {
              std::vector<std::pair<std::string, std::string>> names;
              collect_require_destructure(target, source, names);

              for (auto &[imported, local] : names) {
                append_raw_import(res, required->module, std::move(imported),
                                  std::move(local), false,
                                  required->require_node, source, true);
              }

              if (names.empty())
                append_raw_import(res, required->module, {}, {}, false,
                                  required->require_node, source, true);
            } else {
              append_raw_import(res, required->module, {}, {}, false,
                                required->require_node, source, true);
            }
          } else {
            append_raw_import(res, required->module, {}, {}, false,
                              required->require_node, source, true);
          }

          return true;
        }
      }

      if (simple && !ts_node_is_null(value) &&
          (value_type == "arrow_function" ||
           value_type == "function_expression" ||
           value_type == "generator_function")) {
        const std::string name = trimmed_text(target, source);
        AssignedScope pending{
            .name = name,
            .kind = NodeKind::Function,
            .is_async = has_direct_token(value, "async"),
        };
        assigned.insert_or_assign(ts_node_start_byte(value),
                                  std::move(pending));
        return true;
      }

      if (simple && !ts_node_is_null(value) && value_type == "class") {
        const std::string name = trimmed_text(target, source);
        AssignedScope pending{
            .name = name,
            .kind = NodeKind::Class,
        };
        assigned.insert_or_assign(ts_node_start_byte(value),
                                  std::move(pending));
        return true;
      }

      if (simple && !ts_node_is_null(value) && value_type == "object") {
        const std::string name = trimmed_text(target, source);
        AssignedScope pending{
            .name = name,
            .kind = NodeKind::Variable,
        };
        assigned.insert_or_assign(ts_node_start_byte(value),
                                  std::move(pending));
      }

      const std::string prefix = scope_prefix(n, source, module, assigned);
      std::vector<NodeId> created_ids;

      for (TSNode name_node : names) {
        const std::string name = trimmed_text(name_node, source);
        Node node = make_node(n, name, NodeKind::Variable, source, prefix);
        const NodeId local = res.nodes.size();
        res.nodes.push_back(std::move(node));
        created_ids.push_back(local);
      }

      const std::string snippet =
          ts_node_is_null(value)
              ? std::string{}
              : get_default_snippet(source, node_start_line(value),
                                    node_start_line(value));
      const EdgeLocation location =
          ts_node_is_null(value) ? EdgeLocation{} : edge_location(value);

      if (simple && !created_ids.empty() && !ts_node_is_null(value)) {
        bool is_call = false;
        bool is_new = false;
        auto target_expr = expression_target(value, source, is_call, &is_new);
        RawContainerLiteral container = parse_container_literal(value, source);
        std::vector<RawExpressionStep> chain;
        build_expression_chain(value, source, chain);

        if ((target_expr && !target_expr->empty()) ||
            container.kind != RawContainerKind::None || !chain.empty()) {
          const NodeId scope = nearest_local_definition(n, local_defs);
          res.bindings.push_back({
              .scope_local = scope,
              .scope_start_line = binding_scope_lines(n).first,
              .scope_end_line = binding_scope_lines(n).second,
              .scope_start_byte = binding_scope_bytes(n).first,
              .scope_end_byte = binding_scope_bytes(n).second,
              .node_local = created_ids.front(),
              .name = trimmed_text(target, source),
              .target = target_expr ? std::move(*target_expr) : std::string{},
              .is_call = is_call,
              .is_new = is_new,
              .location = location,
              .default_snippet = snippet,
              .container = std::move(container),
              .chain = std::move(chain),
          });
        }
      } else if (!simple && !created_ids.empty() && !ts_node_is_null(value)) {
        bool is_call = false;
        bool is_new = false;
        auto source_target = expression_target(value, source, is_call, &is_new);
        RawContainerLiteral container = parse_container_literal(value, source);

        if ((source_target && !source_target->empty()) ||
            container.kind != RawContainerKind::None) {
          std::unordered_map<std::uint32_t, NodeId> created_by_name;

          for (std::size_t i = 0; i < names.size() && i < created_ids.size();
               ++i)
            created_by_name[ts_node_start_byte(names[i])] = created_ids[i];

          std::vector<DestructureEntry> entries;
          collect_destructure_entries(target, source, entries);
          const NodeId scope = nearest_local_definition(n, local_defs);

          for (const DestructureEntry &entry : entries) {
            auto found =
                created_by_name.find(ts_node_start_byte(entry.name_node));

            if (found == created_by_name.end())
              continue;

            res.bindings.push_back({
                .scope_local = scope,
                .scope_start_line = binding_scope_lines(n).first,
                .scope_end_line = binding_scope_lines(n).second,
                .scope_start_byte = binding_scope_bytes(n).first,
                .scope_end_byte = binding_scope_bytes(n).second,
                .node_local = found->second,
                .name = trimmed_text(entry.name_node, source),
                .target = {},
                .is_call = is_call,
                .is_new = is_new,
                .location = location,
                .default_snippet = snippet,
                .container = container,
                .destructure_source =
                    source_target ? std::move(*source_target) : std::string{},
                .destructure_property = entry.property,
                .destructure_index = entry.index,
                .destructure_rest = entry.rest,
                .loop_element = false,
            });
          }
        }
      }
    }

    else if (type == "for_in_statement") {
      const TSNode left = child_by_field(n, "left");
      const TSNode right = child_by_field(n, "right");

      if (ts_node_is_null(left) || ts_node_is_null(right))
        return true;

      bool is_call = false;
      bool is_new = false;
      auto source_target = expression_target(right, source, is_call, &is_new);

      if (!source_target || source_target->empty())
        return true;

      const TSNode op = child_by_field(n, "operator");
      const bool is_of =
          !ts_node_is_null(op) && trimmed_text(op, source) == "of";
      const std::string prefix = scope_prefix(n, source, module, assigned);
      const NodeId scope = nearest_local_definition(n, local_defs);
      const EdgeLocation location = edge_location(right);
      const std::string snippet =
          get_default_snippet(source, location.line, location.line);
      std::vector<DestructureEntry> entries;
      collect_destructure_entries(left, source, entries);

      for (const DestructureEntry &entry : entries) {
        const std::string name = trimmed_text(entry.name_node, source);

        if (name.empty())
          continue;

        binding_names.insert(ts_node_start_byte(entry.name_node));
        const NodeId local = res.nodes.size();
        res.nodes.push_back(
            make_node(n, name, NodeKind::Variable, source, prefix));
        res.bindings.push_back({
            .scope_local = scope,
            .scope_start_line = binding_scope_lines(n).first,
            .scope_end_line = binding_scope_lines(n).second,
            .scope_start_byte = binding_scope_bytes(n).first,
            .scope_end_byte = binding_scope_bytes(n).second,
            .node_local = local,
            .name = name,
            .target = {},
            .is_call = is_call,
            .is_new = is_new,
            .location = location,
            .default_snippet = snippet,
            .container = {},
            .destructure_source = *source_target,
            .destructure_property = entry.property,
            .destructure_index = entry.index >= 0 ? entry.index : 0,
            .destructure_rest = entry.rest,
            .loop_element = is_of,
        });
      }
    }

    else if (type == "pair") {
      const TSNode key = child_by_field(n, "key");
      const TSNode value = child_by_field(n, "value");

      if (ts_node_is_null(key) || ts_node_is_null(value))
        return true;

      auto key_name = static_property_name(key, source);

      if (!key_name || key_name->empty())
        return true;

      const std::string_view value_type = ts_node_type(value);

      if (value_type != "arrow_function" &&
          value_type != "function_expression" &&
          value_type != "generator_function")
        return true;

      const TSNode object = ts_node_parent(n);

      if (ts_node_is_null(object) ||
          ts_node_type(object) != std::string_view("object"))
        return true;

      if (!find_assigned(assigned, object))
        return true;

      AssignedScope pending{
          .name = *key_name,
          .kind = NodeKind::Method,
          .is_async = has_direct_token(value, "async"),
          .owner_prefix = {},
          .decorators = {},
      };
      assigned.insert_or_assign(ts_node_start_byte(value), std::move(pending));
    }

    else if (type == "assignment_expression") {
      const TSNode left = child_by_field(n, "left");
      const TSNode right = child_by_field(n, "right");

      if (ts_node_is_null(left) || ts_node_is_null(right))
        return true;

      const auto export_target = parse_export_assignment_target(left, source);

      if (export_target.kind != ExportAssignmentTarget::Kind::None) {
        if (auto required = parse_require_expression(right, source)) {
          handled_require_calls.insert(
              ts_node_start_byte(required->require_node));
          if (!required->derived) {
            const std::string imported =
                required->member.empty() ? "default" : required->member;
            append_raw_import(res, required->module, imported, {}, true,
                              required->require_node, source, true);
          } else {
            append_raw_import(res, required->module, {}, {}, true,
                              required->require_node, source, true);
          }
          return true;
        }

        TSNode unwrapped_right = unwrap_js_expression(right);
        const std::string_view right_type = ts_node_type(unwrapped_right);
        const bool right_is_function = right_type == "arrow_function" ||
                                       right_type == "function_expression" ||
                                       right_type == "generator_function" ||
                                       right_type == "class";

        if (export_target.kind == ExportAssignmentTarget::Kind::ExportsMember) {
          const std::string scope = scope_prefix(n, source, module, assigned);

          if (right_is_function) {
            AssignedScope pending{
                .name = export_target.member,
                .kind = right_type == "class" ? NodeKind::Class
                                              : NodeKind::Function,
                .is_async = has_direct_token(unwrapped_right, "async"),
                .owner_prefix = scope,
            };
            assigned.insert_or_assign(ts_node_start_byte(unwrapped_right),
                                      std::move(pending));
          } else if (right_type != "identifier") {
            Node node = make_node(n, export_target.member, NodeKind::Variable,
                                  source, scope);
            res.nodes.push_back(std::move(node));
          }
        } else if (right_type == "object") {
          AssignedScope pending{
              .name = {},
              .kind = NodeKind::Variable,
              .owner_prefix = scope_prefix(n, source, module, assigned),
          };
          assigned.insert_or_assign(ts_node_start_byte(unwrapped_right),
                                    std::move(pending));
        }

        return true;
      }

      const auto method_owner = parse_method_assignment_owner(left, source);

      if (method_owner.kind != MethodAssignmentOwner::Kind::None) {
        TSNode unwrapped_right = unwrap_js_expression(right);
        const std::string_view right_type = ts_node_type(unwrapped_right);

        if (right_type == "arrow_function" ||
            right_type == "function_expression" ||
            right_type == "generator_function" || right_type == "class") {
          const std::string scope = scope_prefix(n, source, module, assigned);
          const std::string owner_prefix = qualify(scope, method_owner.owner);
          AssignedScope pending{
              .name = method_owner.method,
              .kind =
                  right_type == "class" ? NodeKind::Class : NodeKind::Method,
              .is_async = has_direct_token(unwrapped_right, "async"),
              .visibility = method_owner.method.starts_with('#')
                                ? Visibility::Private
                                : Visibility::Unknown,
              .owner_prefix = owner_prefix,
          };
          assigned.insert_or_assign(ts_node_start_byte(unwrapped_right),
                                    std::move(pending));
        } else if (method_owner.kind == MethodAssignmentOwner::Kind::Object) {
          bool is_call = false;
          bool is_new = false;
          auto target = expression_target(right, source, is_call, &is_new);
          RawContainerLiteral container =
              parse_container_literal(right, source);
          std::vector<RawExpressionStep> chain;
          build_expression_chain(right, source, chain);

          if ((target && !target->empty()) ||
              container.kind != RawContainerKind::None || !chain.empty()) {
            res.property_assignments.push_back({
                .scope_local = nearest_local_definition(n, local_defs),
                .receiver = method_owner.owner,
                .property = method_owner.method,
                .target = target ? std::move(*target) : std::string{},
                .is_call = is_call,
                .is_new = is_new,
                .container = std::move(container),
                .chain = std::move(chain),
            });
          }
        }

        return true;
      }

      if (ts_node_type(left) == std::string_view("member_expression")) {
        const TSNode object = child_by_field(left, "object");
        const TSNode property = child_by_field(left, "property");

        if (ts_node_is_null(object) || ts_node_is_null(property) ||
            ts_node_type(object) != std::string_view("this") ||
            (ts_node_type(property) !=
                 std::string_view("property_identifier") &&
             ts_node_type(property) !=
                 std::string_view("private_property_identifier")))
          return true;

        const NodeId local = nearest_local_definition(n, local_defs);

        if (local == kInvalidNodeId || local >= res.nodes.size())
          return true;

        const Node &owner_node = res.nodes[local];
        std::string owner_qname;

        if (owner_node.kind == NodeKind::Class ||
            owner_node.kind == NodeKind::Function) {
          owner_qname = owner_node.qualified_name;
        } else if (owner_node.kind == NodeKind::Method) {
          const auto dot = owner_node.qualified_name.rfind('.');
          if (dot != std::string::npos)
            owner_qname = owner_node.qualified_name.substr(0, dot);
        }

        NodeId scope = local;

        if (!owner_qname.empty() && owner_qname != owner_node.qualified_name) {
          const NodeId owner_local =
              find_local_node_by_qname(res.nodes, owner_qname);
          if (owner_local != kInvalidNodeId)
            scope = owner_local;
        }

        bool is_call = false;
        bool is_new = false;
        auto target = expression_target(right, source, is_call, &is_new);
        RawContainerLiteral container = parse_container_literal(right, source);
        std::vector<RawExpressionStep> chain;
        build_expression_chain(right, source, chain);

        if ((!target || target->empty()) &&
            container.kind == RawContainerKind::None && chain.empty())
          return true;

        const EdgeLocation location = edge_location(right);
        res.bindings.push_back({
            .scope_local = scope,
            .scope_start_line = 0,
            .scope_end_line = 0,
            .scope_start_byte = 0,
            .scope_end_byte = 0,
            .node_local = kInvalidNodeId,
            .name = trimmed_text(property, source),
            .target = target ? std::move(*target) : std::string{},
            .is_call = is_call,
            .is_new = is_new,
            .location = location,
            .default_snippet =
                get_default_snippet(source, location.line, location.line),
            .container = std::move(container),
            .chain = std::move(chain),
        });

        return true;
      }

      if (ts_node_type(left) == std::string_view("object_pattern") ||
          ts_node_type(left) == std::string_view("array_pattern")) {
        bool is_call = false;
        bool is_new = false;
        auto source_target = expression_target(right, source, is_call, &is_new);
        RawContainerLiteral container = parse_container_literal(right, source);

        if ((source_target && !source_target->empty()) ||
            container.kind != RawContainerKind::None) {
          std::vector<DestructureEntry> entries;
          collect_destructure_entries(left, source, entries);
          const EdgeLocation location = edge_location(right);
          const std::string snippet =
              get_default_snippet(source, location.line, location.line);

          for (const DestructureEntry &entry : entries) {
            const std::string name = trimmed_text(entry.name_node, source);

            if (name.empty())
              continue;

            const NodeId scope =
                assignment_binding_scope(n, name, local_defs, res);
            const auto scope_lines = assignment_scope_lines(res, scope, name);
            const auto scope_bytes = assignment_scope_bytes(res, scope, name);
            res.bindings.push_back({
                .scope_local = scope,
                .scope_start_line = scope_lines.first,
                .scope_end_line = scope_lines.second,
                .scope_start_byte = scope_bytes.first,
                .scope_end_byte = scope_bytes.second,
                .node_local = kInvalidNodeId,
                .name = name,
                .target = {},
                .is_call = is_call,
                .is_new = is_new,
                .location = location,
                .default_snippet = snippet,
                .container = container,
                .destructure_source =
                    source_target ? std::move(*source_target) : std::string{},
                .destructure_property = entry.property,
                .destructure_index = entry.index,
                .destructure_rest = entry.rest,
                .loop_element = false,
            });
          }
        }

        return true;
      }

      if (ts_node_type(left) == std::string_view("identifier")) {
        bool is_call = false;
        bool is_new = false;
        auto target = expression_target(right, source, is_call, &is_new);
        RawContainerLiteral container = parse_container_literal(right, source);
        std::vector<RawExpressionStep> chain;
        build_expression_chain(right, source, chain);

        if ((target && !target->empty()) ||
            container.kind != RawContainerKind::None || !chain.empty()) {
          const std::string name = trimmed_text(left, source);
          const EdgeLocation location = edge_location(right);
          const NodeId scope =
              assignment_binding_scope(n, name, local_defs, res);
          const auto scope_lines = assignment_scope_lines(res, scope, name);
          const auto scope_bytes = assignment_scope_bytes(res, scope, name);
          res.bindings.push_back({
              .scope_local = scope,
              .scope_start_line = scope_lines.first,
              .scope_end_line = scope_lines.second,
              .scope_start_byte = scope_bytes.first,
              .scope_end_byte = scope_bytes.second,
              .node_local = kInvalidNodeId,
              .name = name,
              .target = target ? std::move(*target) : std::string{},
              .is_call = is_call,
              .is_new = is_new,
              .location = location,
              .default_snippet =
                  get_default_snippet(source, location.line, location.line),
              .container = std::move(container),
              .chain = std::move(chain),
          });
        }
      }
    }

    else if (type == "import_statement" || type == "export_statement") {
      append_import_facts(n, source, res);
    }

    else if (type == "call_expression" || type == "new_expression") {
      if (type == "call_expression") {
        if (auto property = parse_define_property(n, source)) {
          res.property_assignments.push_back({
              .scope_local = nearest_local_definition(n, local_defs),
              .receiver = std::move(property->receiver),
              .property = std::move(property->property),
              .target = std::move(property->target),
              .is_call = property->is_call,
              .is_new = property->is_new,
          });
        }
      }

      bool handled_require = false;

      if (type == "call_expression") {
        if (auto required = parse_require_call(n, source)) {
          handled_require = true;
          if (handled_require_calls.insert(ts_node_start_byte(n)).second &&
              required->module.starts_with('.')) {
            append_raw_import(res, required->module, {}, {}, false, n, source,
                              true);
          }
        }
      }

      if (!handled_require &&
          !handled_require_calls.contains(ts_node_start_byte(n)))
        append_call_ref(n, source, local_defs, res);
    }

    else if (type == "return_statement") {
      TSNode expression{};
      const std::uint32_t count = ts_node_child_count(n);

      for (std::uint32_t i = 0; i < count; ++i) {
        const TSNode child = ts_node_child(n, i);

        if (ts_node_is_named(child) &&
            ts_node_type(child) != std::string_view("comment")) {
          expression = child;
          break;
        }
      }

      if (!ts_node_is_null(expression)) {
        bool is_call = false;
        bool is_new = false;
        auto target = expression_target(expression, source, is_call, &is_new);
        RawContainerLiteral container =
            parse_container_literal(expression, source);
        std::vector<RawExpressionStep> chain;
        build_expression_chain(expression, source, chain);

        if ((target && !target->empty()) ||
            container.kind != RawContainerKind::None || !chain.empty()) {
          const NodeId source_local = nearest_local_definition(n, local_defs);

          if (source_local != kInvalidNodeId) {
            res.return_types.push_back({
                .node_local = source_local,
                .target = target ? std::move(*target) : std::string{},
                .is_call = is_call,
                .is_new = is_new,
                .is_annotation = false,
                .container = std::move(container),
                .chain = std::move(chain),
            });
          }
        }
      }
    }

    else if (type == "catch_clause") {
      const TSNode parameter = child_by_field(n, "parameter");

      if (ts_node_is_null(parameter))
        return true;

      const std::string prefix = scope_prefix(n, source, module, assigned);
      const NodeId scope = nearest_local_definition(n, local_defs);
      const EdgeLocation location = edge_location(parameter);
      const std::string snippet =
          get_default_snippet(source, location.line, location.line);

      std::vector<DestructureEntry> entries;

      if (ts_node_type(parameter) == std::string_view("identifier")) {
        entries.push_back({
            .name_node = parameter,
            .property = {},
            .index = -1,
            .rest = false,
        });
      } else {
        collect_destructure_entries(parameter, source, entries);
      }

      for (const DestructureEntry &entry : entries) {
        const std::string name = trimmed_text(entry.name_node, source);

        if (name.empty())
          continue;

        binding_names.insert(ts_node_start_byte(entry.name_node));
        const NodeId local = res.nodes.size();
        res.nodes.push_back(make_node(parameter, entry.name_node,
                                      NodeKind::Variable, source, prefix));
        res.bindings.push_back({
            .scope_local = scope,
            .scope_start_line = binding_scope_lines(n).first,
            .scope_end_line = binding_scope_lines(n).second,
            .scope_start_byte = binding_scope_bytes(n).first,
            .scope_end_byte = binding_scope_bytes(n).second,
            .node_local = local,
            .name = name,
            .target = {},
            .is_call = false,
            .is_new = false,
            .location = location,
            .default_snippet = snippet,
            .container = {},
            .destructure_source = {},
            .destructure_property = entry.property,
            .destructure_index = entry.index >= 0 ? entry.index : 0,
            .destructure_rest = entry.rest,
            .loop_element = false,
        });
      }
    }

    return true;
  });

  append_jsx_refs(root, source, local_defs, res);
  append_reference_refs(root, source, local_defs, binding_names, res);
  append_local_edges(res);

  return res;
}

} // namespace qdcg::core::lang::ts
