#include "core/errors.hpp"
#include "core/lang/ts/common.hpp"
#include "core/lang/ts/cursor.hpp"
#include "core/lang/ts/pythontsextractor.hpp"
#include "core/lang/ts/tsextractor.hpp"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

#include <tree_sitter/api.h>
extern "C" const TSLanguage *tree_sitter_python(void);

#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qdcg::core::lang::ts {

namespace {

NodeKind function_kind(TSNode fn) {
  TSNode parent = ts_node_parent(fn);

  while (!ts_node_is_null(parent)) {
    std::string_view pt = ts_node_type(parent);

    if (pt == "class_definition")
      return NodeKind::Method;

    if (pt == "function_definition")
      return NodeKind::Function;

    parent = ts_node_parent(parent);
  }

  return NodeKind::Function;
}

bool is_class_or_module_scope(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    std::string_view pt = ts_node_type(parent);

    if (pt == "function_definition" || pt == "lambda")
      return false;

    if (pt == "class_definition")
      return true;

    if (pt == "module")
      return true;

    parent = ts_node_parent(parent);
  }

  return false;
}

std::string scope_prefix(TSNode span_node, std::string_view source,
                         std::string_view module) {
  std::vector<std::string> scopes;
  TSNode parent = ts_node_parent(span_node);

  while (!ts_node_is_null(parent)) {
    std::string_view pt = ts_node_type(parent);

    if (pt == "function_definition" || pt == "class_definition") {
      TSNode pn = child_by_field(parent, "name");

      if (!ts_node_is_null(pn))
        scopes.emplace_back(node_text(pn, source));
    }

    parent = ts_node_parent(parent);
  }

  std::reverse(scopes.begin(), scopes.end());

  std::string qualified(module);

  for (const auto &s : scopes) {
    if (!qualified.empty())
      qualified += '.';

    qualified += s;
  }

  return qualified;
}

std::string scope_prefix_including(TSNode fn, std::string_view source,
                                   std::string_view module) {
  TSNode body = child_by_field(fn, "body");

  return scope_prefix(ts_node_is_null(body) ? fn : body, source, module);
}

Node make_node_with_prefix(TSNode span_node, TSNode name_node, NodeKind kind,
                           std::string_view source, std::string_view prefix) {
  std::string name(node_text(name_node, source));
  std::string qualified(prefix);

  if (!qualified.empty())
    qualified += '.';

  qualified += name;

  return Node{
      .kind = kind,
      .name = std::move(name),
      .qualified_name = std::move(qualified),
      .file_id = kInvalidNodeId,
      .start_line = node_start_line(span_node),
      .end_line = node_end_line(span_node),
      .default_snippet = get_default_snippet(source, node_start_line(span_node),
                                             node_end_line(span_node)),
  };
}

std::string decorator_name(TSNode decorator, std::string_view source) {
  std::string_view text = node_text(decorator, source);

  if (text.starts_with('@'))
    text.remove_prefix(1);

  if (const auto paren = text.find('('); paren != std::string_view::npos)
    text = text.substr(0, paren);

  while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    text.remove_prefix(1);

  while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                           text.back() == '\r' || text.back() == '\n'))
    text.remove_suffix(1);

  return std::string(text);
}

bool decorator_matches(std::string_view name, std::string_view expected) {
  if (name == expected)
    return true;

  if (name.size() <= expected.size())
    return false;

  return name.ends_with(expected) &&
         name[name.size() - expected.size() - 1] == '.';
}

NodeModifiers extract_modifiers(TSNode n, std::string_view source) {
  NodeModifiers modifiers;

  if (std::string_view(ts_node_type(n)) == "function_definition") {
    const std::uint32_t count = ts_node_child_count(n);

    for (std::uint32_t i = 0; i < count; ++i) {
      if (std::string_view(ts_node_type(ts_node_child(n, i))) == "async") {
        modifiers.is_async = true;
        break;
      }
    }
  }

  const TSNode parent = ts_node_parent(n);

  if (!ts_node_is_null(parent) &&
      std::string_view(ts_node_type(parent)) == "decorated_definition") {
    const std::uint32_t count = ts_node_child_count(parent);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode child = ts_node_child(parent, i);

      if (std::string_view(ts_node_type(child)) != "decorator")
        continue;

      const std::string name = decorator_name(child, source);

      if (decorator_matches(name, "staticmethod"))
        modifiers.is_static = true;
      else if (decorator_matches(name, "abstractmethod") ||
               decorator_matches(name, "abstractproperty"))
        modifiers.is_abstract = true;
      else if (decorator_matches(name, "override"))
        modifiers.is_override = true;
      else if (decorator_matches(name, "overload"))
        modifiers.is_overload = true;
    }
  }

  return modifiers;
}

std::vector<Decorator> extract_decorators(TSNode n, std::string_view source) {
  std::vector<Decorator> decorators;

  const TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent) ||
      std::string_view(ts_node_type(parent)) != "decorated_definition")
    return decorators;

  const std::uint32_t count = ts_node_child_count(parent);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(parent, i);

    if (std::string_view(ts_node_type(child)) != "decorator")
      continue;

    Decorator decorator{
        .name = decorator_name(child, source),
        .args = {},
        .line = node_start_line(child),
    };

    TSNode expression{};
    const std::uint32_t child_count = ts_node_child_count(child);

    for (std::uint32_t j = 0; j < child_count; ++j) {
      const TSNode candidate = ts_node_child(child, j);

      if (ts_node_is_named(candidate)) {
        expression = candidate;
        break;
      }
    }

    if (!ts_node_is_null(expression) &&
        std::string_view(ts_node_type(expression)) == "call") {
      const TSNode arguments = child_by_field(expression, "arguments");

      if (!ts_node_is_null(arguments)) {
        std::string_view args_text = node_text(arguments, source);

        if (args_text.size() >= 2 && args_text.front() == '(' &&
            args_text.back() == ')')
          args_text = args_text.substr(1, args_text.size() - 2);

        decorator.args = std::string(args_text);
      }
    }

    decorators.push_back(std::move(decorator));
  }

  return decorators;
}

Node make_node(TSNode span_node, TSNode name_node, NodeKind kind,
               std::string_view source, std::string_view module) {
  Node node = make_node_with_prefix(span_node, name_node, kind, source,
                                    scope_prefix(span_node, source, module));
  node.modifiers = extract_modifiers(span_node, source);
  node.decorators = extract_decorators(span_node, source);
  return node;
}

struct Declarations {
  std::unordered_set<std::string_view> global;
  std::unordered_set<std::string_view> nonlocal;
};

using DeclarationsCache = std::unordered_map<std::uint32_t, Declarations>;

Declarations collect_declarations(TSNode fn, std::string_view source) {
  Declarations out;
  TSNode body = child_by_field(fn, "body");

  if (ts_node_is_null(body))
    return out;

  walk_preorder(body, [&](TSNode n) {
    if (!ts_node_eq(n, body)) {
      std::string_view t = ts_node_type(n);

      if (t == "function_definition" || t == "class_definition" ||
          t == "lambda")
        return false;
    }

    std::string_view t = ts_node_type(n);

    if (t == "global_statement" || t == "nonlocal_statement") {
      auto &names = t == "global_statement" ? out.global : out.nonlocal;
      const std::uint32_t count = ts_node_child_count(n);

      for (std::uint32_t i = 0; i < count; ++i) {
        TSNode child = ts_node_child(n, i);

        if (ts_node_is_named(child))
          names.insert(node_text(child, source));
      }
    }

    return true;
  });

  return out;
}

Declarations &declarations_for(TSNode fn, std::string_view source,
                               DeclarationsCache &cache) {
  const std::uint32_t key = ts_node_start_byte(fn);
  auto [it, inserted] = cache.try_emplace(key);

  if (inserted)
    it->second = collect_declarations(fn, source);

  return it->second;
}

TSNode nearest_function(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    std::string_view pt = ts_node_type(parent);

    if (pt == "lambda")
      return {};

    if (pt == "function_definition")
      return parent;

    parent = ts_node_parent(parent);
  }

  return {};
}

std::optional<std::string> binding_prefix(TSNode span, std::string_view name,
                                          std::string_view source,
                                          std::string_view module,
                                          DeclarationsCache &cache) {
  if (is_class_or_module_scope(span))
    return scope_prefix(span, source, module);

  TSNode fn = nearest_function(span);

  if (ts_node_is_null(fn))
    return std::nullopt;

  const auto &decl = declarations_for(fn, source, cache);

  if (decl.global.contains(name))
    return std::string(module);

  if (decl.nonlocal.contains(name)) {
    TSNode outer = nearest_function(fn);

    if (ts_node_is_null(outer))
      return std::nullopt;

    return scope_prefix_including(outer, source, module);
  }

  return scope_prefix(span, source, module);
}

template <typename PrefixFn>
void append_binding_nodes(TSNode target, TSNode span, NodeKind kind,
                          std::string_view source, std::vector<Node> &out,
                          PrefixFn &prefix_for,
                          std::unordered_set<std::uint32_t> *binding_names) {
  if (ts_node_is_null(target))
    return;

  std::string_view t = ts_node_type(target);

  if (t == "identifier") {
    const std::string name(node_text(target, source));

    if (binding_names)
      binding_names->insert(ts_node_start_byte(target));

    if (auto prefix = prefix_for(target, name)) {
      out.push_back(make_node_with_prefix(span, target, kind, source, *prefix));
    }

    return;
  }

  if (t == "attribute" || t == "subscript")
    return;

  if (t == "pattern_list" || t == "tuple_pattern" || t == "list_pattern" ||
      t == "list" || t == "tuple" || t == "parenthesized_expression" ||
      t == "as_pattern_target" || t == "list_splat_pattern" ||
      t == "dictionary_splat_pattern") {
    const std::uint32_t count = ts_node_child_count(target);

    for (std::uint32_t i = 0; i < count; ++i) {
      TSNode child = ts_node_child(target, i);

      if (ts_node_is_named(child))
        append_binding_nodes(child, span, kind, source, out, prefix_for,
                             binding_names);
    }
  }
}

std::string trimmed_text(TSNode node, std::string_view source);

std::string parameter_annotation(TSNode param, std::string_view source) {
  const std::string_view type = ts_node_type(param);

  if (type != "typed_parameter" && type != "typed_default_parameter")
    return {};

  const TSNode annotation = child_by_field(param, "type");

  if (ts_node_is_null(annotation))
    return {};

  return trimmed_text(annotation, source);
}

void append_parameter_node(
    TSNode param, std::string_view source, std::string_view prefix,
    NodeId function_local, std::uint32_t parameter_index,
    std::vector<Node> &out, std::unordered_set<std::uint32_t> *binding_names,
    std::vector<RawParameterBinding> &parameter_bindings) {
  auto prefix_for = [&](TSNode, std::string_view) {
    return std::optional<std::string>(prefix);
  };

  const std::string annotation = parameter_annotation(param, source);
  const std::size_t before = out.size();
  std::string_view t = ts_node_type(param);

  if (t == "identifier" || t == "list_splat_pattern" ||
      t == "dictionary_splat_pattern" || t == "tuple_pattern") {
    append_binding_nodes(param, param, NodeKind::Parameter, source, out,
                         prefix_for, binding_names);
  } else if (t == "default_parameter" || t == "typed_default_parameter") {
    TSNode name = child_by_field(param, "name");

    if (!ts_node_is_null(name)) {
      append_binding_nodes(name, param, NodeKind::Parameter, source, out,
                           prefix_for, binding_names);
    }
  } else if (t == "typed_parameter") {
    const std::uint32_t count = ts_node_child_count(param);

    for (std::uint32_t i = 0; i < count; ++i) {
      TSNode child = ts_node_child(param, i);

      if (!ts_node_is_named(child))
        continue;

      std::string_view ct = ts_node_type(child);

      if (ct == "identifier" || ct == "list_splat_pattern" ||
          ct == "dictionary_splat_pattern") {
        append_binding_nodes(child, param, NodeKind::Parameter, source, out,
                             prefix_for, binding_names);
        break;
      }
    }
  }

  for (std::size_t i = before; i < out.size(); ++i) {
    parameter_bindings.push_back({
        .function_local = function_local,
        .parameter_qname = out[i].qualified_name,
        .index = parameter_index,
        .property = {},
        .name = out[i].name,
        .type_target = annotation,
    });
  }
}

void append_function_parameters(
    TSNode fn, NodeId function_local, std::string_view source,
    std::string_view module, std::vector<Node> &out,
    std::unordered_set<std::uint32_t> *binding_names,
    std::vector<RawParameterBinding> &parameter_bindings) {
  TSNode params = child_by_field(fn, "parameters");

  if (ts_node_is_null(params))
    return;

  const std::string prefix = scope_prefix(params, source, module);
  const std::uint32_t count = ts_node_child_count(params);
  std::uint32_t parameter_index = 0;

  for (std::uint32_t i = 0; i < count; ++i) {
    TSNode child = ts_node_child(params, i);

    if (!ts_node_is_named(child))
      continue;

    const std::string_view type = ts_node_type(child);

    if (type == "keyword_separator" || type == "positional_separator" ||
        type == "comment")
      continue;

    append_parameter_node(child, source, prefix, function_local,
                          parameter_index, out, binding_names,
                          parameter_bindings);
    ++parameter_index;
  }
}

NodeId nearest_local_definition(
    TSNode n, const std::unordered_map<std::uint32_t, NodeId> &local_defs) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    std::string_view t = ts_node_type(parent);

    if (t == "class_definition" || t == "function_definition") {
      auto it = local_defs.find(ts_node_start_byte(parent));

      if (it != local_defs.end())
        return it->second;
    }

    parent = ts_node_parent(parent);
  }

  return kInvalidNodeId;
}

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

std::optional<std::string> simple_binding_name(TSNode target,
                                               std::string_view source) {
  if (ts_node_is_null(target))
    return std::nullopt;

  if (std::string_view(ts_node_type(target)) == "identifier")
    return trimmed_text(target, source);

  if (std::string_view(ts_node_type(target)) == "as_pattern_target") {
    TSNode identifier = find_first_of_type(target, "identifier");

    if (!ts_node_is_null(identifier))
      return trimmed_text(identifier, source);

    std::string text = trimmed_text(target, source);

    if (!text.empty() && text.find_first_of(" \t\r\n") == std::string::npos)
      return text;
  }

  return std::nullopt;
}

TSNode unwrap_parenthesized(TSNode node) {
  while (!ts_node_is_null(node) &&
         std::string_view(ts_node_type(node)) == "parenthesized_expression") {
    TSNode child{};
    const std::uint32_t count = ts_node_child_count(node);

    for (std::uint32_t i = 0; i < count; ++i) {
      const TSNode candidate = ts_node_child(node, i);

      if (ts_node_is_named(candidate)) {
        child = candidate;
        break;
      }
    }

    if (ts_node_is_null(child))
      break;

    node = child;
  }

  return node;
}

std::optional<std::string>
expression_target(TSNode expression, std::string_view source, bool &is_call) {
  expression = unwrap_parenthesized(expression);

  if (ts_node_is_null(expression))
    return std::nullopt;

  const std::string_view type = ts_node_type(expression);

  if (type == "call") {
    TSNode function = child_by_field(expression, "function");

    if (ts_node_is_null(function))
      return std::nullopt;

    function = unwrap_parenthesized(function);

    if (ts_node_is_null(function) ||
        (std::string_view(ts_node_type(function)) != "identifier" &&
         std::string_view(ts_node_type(function)) != "attribute"))
      return std::nullopt;

    std::string target = trimmed_text(function, source);
    if (target.empty())
      return std::nullopt;

    is_call = true;
    return target;
  }

  if (type == "identifier" || type == "attribute") {
    std::string target = trimmed_text(expression, source);
    if (target.empty())
      return std::nullopt;

    is_call = false;
    return target;
  }

  return std::nullopt;
}

bool append_binding_fact(
    TSNode statement, TSNode target_node, TSNode value_node,
    std::string_view source,
    const std::unordered_map<std::uint32_t, NodeId> &local_defs,
    NodeId node_local, SynResult &res) {
  auto name = simple_binding_name(target_node, source);
  if (!name)
    return false;

  bool is_call = false;
  auto target = expression_target(value_node, source, is_call);
  if (!target || target->empty())
    return false;

  const EdgeLocation location = edge_location(value_node);
  res.bindings.push_back({
      .scope_local = nearest_local_definition(statement, local_defs),
      .node_local = node_local,
      .name = std::move(*name),
      .target = std::move(*target),
      .is_call = is_call,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
  });
  return true;
}

std::vector<RawCallArgument> python_call_arguments(TSNode call,
                                                   std::string_view source) {
  std::vector<RawCallArgument> out;
  const TSNode arguments = child_by_field(call, "arguments");

  if (ts_node_is_null(arguments))
    return out;

  const std::uint32_t count = ts_node_child_count(arguments);

  for (std::uint32_t i = 0; i < count; ++i) {
    const TSNode child = ts_node_child(arguments, i);

    if (!ts_node_is_named(child) ||
        ts_node_type(child) == std::string_view("comment"))
      continue;

    const std::string_view type = ts_node_type(child);

    if (type == "keyword_argument") {
      const TSNode name = child_by_field(child, "name");
      const TSNode value = child_by_field(child, "value");
      bool is_call = false;
      auto target = expression_target(value, source, is_call);

      if (ts_node_is_null(name) || !target || target->empty())
        continue;

      out.push_back({
          .target = std::move(*target),
          .is_call = is_call,
          .is_new = false,
          .properties = {},
          .keyword = trimmed_text(name, source),
      });
      continue;
    }

    if (type == "list_splat_pattern" || type == "dictionary_splat_pattern" ||
        type == "generator_expression") {
      out.push_back({});
      continue;
    }

    bool is_call = false;
    auto target = expression_target(child, source, is_call);

    if (!target || target->empty()) {
      out.push_back({});
      continue;
    }

    out.push_back({
        .target = std::move(*target),
        .is_call = is_call,
        .is_new = false,
        .properties = {},
        .keyword = {},
    });
  }

  return out;
}

void append_call_ref(
    TSNode call, std::string_view source,
    const std::unordered_map<std::uint32_t, NodeId> &local_defs,
    SynResult &res) {
  TSNode fn = child_by_field(call, "function");

  if (ts_node_is_null(fn))
    return;

  std::string_view t = ts_node_type(fn);

  if (t != "identifier" && t != "attribute")
    return;

  std::string target(node_text(fn, source));

  if (target.empty())
    return;

  const EdgeLocation location = edge_location(call);
  res.unresolved_refs.push_back({
      .src_local = nearest_local_definition(call, local_defs),
      .target = std::move(target),
      .kind = EdgeKind::Calls,
      .location = location,
      .default_snippet =
          get_default_snippet(source, location.line, location.line),
      .call_arguments = python_call_arguments(call, source),
  });
}

void append_inherit_refs(TSNode class_node, NodeId class_local,
                         std::string_view source, SynResult &res) {
  TSNode superclasses = child_by_field(class_node, "superclasses");

  if (ts_node_is_null(superclasses))
    return;

  const std::uint32_t count = ts_node_child_count(superclasses);

  for (std::uint32_t i = 0; i < count; ++i) {
    TSNode child = ts_node_child(superclasses, i);

    if (!ts_node_is_named(child))
      continue;

    if (ts_node_type(child) == std::string_view("keyword_argument"))
      continue;

    std::string target(node_text(child, source));

    if (target.empty())
      continue;

    const EdgeLocation location = edge_location(child);
    res.unresolved_refs.push_back({
        .src_local = class_local,
        .target = std::move(target),
        .kind = EdgeKind::Inherits,
        .location = location,
        .default_snippet =
            get_default_snippet(source, location.line, location.line),
    });
  }
}

std::string_view child_field_name(TSNode parent, std::uint32_t index) {
  const char *field = ts_node_field_name_for_child(parent, index);

  return field ? std::string_view(field) : std::string_view{};
}

std::string import_module_name(TSNode node, std::string_view source,
                               std::uint32_t &level) {
  level = 0;

  if (ts_node_is_null(node))
    return {};

  std::string_view text = node_text(node, source);

  while (level < text.size() && text[level] == '.')
    ++level;

  return std::string(text.substr(level));
}

void append_import_facts(TSNode n, std::string_view source, NodeId src_local,
                         SynResult &res) {
  if (ts_node_type(n) == std::string_view("import_statement")) {
    const std::uint32_t count = ts_node_child_count(n);

    for (std::uint32_t i = 0; i < count; ++i) {
      if (child_field_name(n, i) != std::string_view("name"))
        continue;

      TSNode child = ts_node_child(n, i);
      TSNode name_node = child;
      TSNode alias_node = {};

      if (ts_node_type(child) == std::string_view("aliased_import")) {
        name_node = child_by_field(child, "name");
        alias_node = child_by_field(child, "alias");
      }

      const EdgeLocation location = edge_location(n);
      res.imports.push_back({
          .src_local = src_local,
          .module = std::string(node_text(name_node, source)),
          .name = {},
          .alias = alias_node.id ? std::string(node_text(alias_node, source))
                                 : std::string{},
          .level = 0,
          .is_from = false,
          .location = location,
          .default_snippet =
              get_default_snippet(source, location.line, location.line),
      });
    }

    return;
  }

  if (ts_node_type(n) != std::string_view("import_from_statement"))
    return;

  std::uint32_t level = 0;
  const std::string module =
      import_module_name(child_by_field(n, "module_name"), source, level);

  const std::uint32_t count = ts_node_child_count(n);

  for (std::uint32_t i = 0; i < count; ++i) {
    const std::string_view field = child_field_name(n, i);
    TSNode child = ts_node_child(n, i);

    if (field == std::string_view("name")) {
      TSNode name_node = child;
      TSNode alias_node = {};

      if (ts_node_type(child) == std::string_view("aliased_import")) {
        name_node = child_by_field(child, "name");
        alias_node = child_by_field(child, "alias");
      }

      const EdgeLocation location = edge_location(n);
      res.imports.push_back({
          .src_local = src_local,
          .module = module,
          .name = std::string(node_text(name_node, source)),
          .alias = alias_node.id ? std::string(node_text(alias_node, source))
                                 : std::string{},
          .level = level,
          .is_from = true,
          .location = location,
          .default_snippet =
              get_default_snippet(source, location.line, location.line),
      });
    } else if (ts_node_type(child) == std::string_view("wildcard_import")) {
      const EdgeLocation location = edge_location(n);
      res.imports.push_back({
          .src_local = src_local,
          .module = module,
          .name = "*",
          .alias = {},
          .level = level,
          .is_from = true,
          .location = location,
          .default_snippet =
              get_default_snippet(source, location.line, location.line),
      });
    }
  }
}

bool node_within(TSNode node, TSNode container) {
  if (ts_node_is_null(container))
    return false;

  return ts_node_start_byte(node) >= ts_node_start_byte(container) &&
         ts_node_end_byte(node) <= ts_node_end_byte(container);
}

bool is_binding_target(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    std::string_view t = ts_node_type(parent);

    if (t == "assignment" || t == "augmented_assignment" ||
        t == "for_statement" || t == "named_expression" ||
        t == "type_alias_statement") {
      const char *field = t == "named_expression" ? "name" : "left";

      if (node_within(n, child_by_field(parent, field)))
        return true;
    }

    if (t == "as_pattern" || t == "except_clause") {
      if (node_within(n, child_by_field(parent, "alias")))
        return true;
    }

    if (t == "function_definition" || t == "class_definition" ||
        t == "lambda" || t == "module")
      break;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_inside_import(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    std::string_view t = ts_node_type(parent);

    if (t == "import_statement" || t == "import_from_statement")
      return true;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_inside_declaration(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    std::string_view t = ts_node_type(parent);

    if (t == "global_statement" || t == "nonlocal_statement")
      return true;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_inside_superclasses(TSNode n) {
  TSNode parent = ts_node_parent(n);

  while (!ts_node_is_null(parent)) {
    if (ts_node_type(parent) == std::string_view("class_definition")) {
      TSNode superclasses = child_by_field(parent, "superclasses");
      return node_within(n, superclasses);
    }

    if (ts_node_type(parent) == std::string_view("function_definition") ||
        ts_node_type(parent) == std::string_view("lambda"))
      return false;

    parent = ts_node_parent(parent);
  }

  return false;
}

bool is_call_function(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent) ||
      ts_node_type(parent) != std::string_view("call"))
    return false;

  return ts_node_eq(child_by_field(parent, "function"), n);
}

bool is_keyword_argument_name(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent) ||
      ts_node_type(parent) != std::string_view("keyword_argument"))
    return false;

  return ts_node_eq(child_by_field(parent, "name"), n);
}

bool is_nested_attribute(TSNode n) {
  TSNode parent = ts_node_parent(n);

  if (ts_node_is_null(parent) ||
      ts_node_type(parent) != std::string_view("attribute"))
    return false;

  return ts_node_eq(child_by_field(parent, "object"), n);
}

void append_reference_refs(
    TSNode root, std::string_view source,
    const std::unordered_map<std::uint32_t, NodeId> &local_defs,
    const std::unordered_set<std::uint32_t> &binding_names, SynResult &res) {
  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    const std::string_view t = ts_node_type(n);
    const bool identifier = t == "identifier";
    const bool attribute = t == "attribute";

    if (!identifier && !attribute)
      return true;

    if (binding_names.contains(ts_node_start_byte(n)) || is_binding_target(n) ||
        is_inside_import(n) || is_inside_declaration(n) ||
        is_inside_superclasses(n) || is_call_function(n))
      return true;

    if (identifier) {
      TSNode parent = ts_node_parent(n);

      if (!ts_node_is_null(parent) &&
          ts_node_type(parent) == std::string_view("attribute"))
        return true;

      if (is_keyword_argument_name(n))
        return true;
    } else if (is_nested_attribute(n)) {
      return true;
    }

    std::string target(node_text(n, source));

    if (target.empty())
      return true;

    if (attribute && (target.find('(') != std::string::npos ||
                      target.find('[') != std::string::npos))
      return true;

    const EdgeLocation location = edge_location(n);
    res.unresolved_refs.push_back({
        .src_local = nearest_local_definition(n, local_defs),
        .target = std::move(target),
        .kind = EdgeKind::References,
        .location = location,
        .default_snippet =
            get_default_snippet(source, location.line, location.line),
    });

    return true;
  });
}

void append_local_edges(SynResult &res) {
  std::unordered_map<std::string, NodeId> definitions;

  for (NodeId i = 0; i < res.nodes.size(); ++i) {
    const Node &n = res.nodes[i];

    if (n.kind == NodeKind::Class || n.kind == NodeKind::Function ||
        n.kind == NodeKind::Method)
      definitions.try_emplace(n.qualified_name, i);
  }

  for (NodeId i = 0; i < res.nodes.size(); ++i) {
    const Node &n = res.nodes[i];
    auto dot = n.qualified_name.rfind('.');

    if (dot == std::string::npos)
      continue;

    auto parent = definitions.find(n.qualified_name.substr(0, dot));

    if (parent != definitions.end()) {
      res.local_edges.push_back({
          .src_local = parent->second,
          .dst_local = i,
          .kind = EdgeKind::Contains,
      });
    }
  }
}

} // namespace

std::string
PythonTSExtractor::module_name(const std::filesystem::path &abs_path) const {
  auto rel = std::filesystem::relative(abs_path, repo_root());
  std::string s = rel.generic_string();

  if (s.ends_with(".py"))
    s.resize(s.size() - 3);

  std::replace(s.begin(), s.end(), '/', '.');

  if (s == "__init__")
    return {};

  constexpr std::string_view package_init = ".__init__";

  if (s.ends_with(package_init))
    s.resize(s.size() - package_init.size());

  return s;
}

SynResult
PythonTSExtractor::extract_syn(const std::filesystem::path &abs_path) {
  SynResult res;

  std::ifstream in(abs_path, std::ios::binary);
  if (!in)
    throw errors::extraction_error("cannot open " + abs_path.string());

  std::string source((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());

  thread_local TSParser *parser = [] {
    TSParser *p = ts_parser_new();
    ts_parser_set_language(p, tree_sitter_python());
    return p;
  }();

  res.tstree.reset(
      ts_parser_parse_string(parser, nullptr, source.c_str(),
                             static_cast<std::uint32_t>(source.size())));

  if (!res.tstree) {
    throw errors::extraction_error("parse failed for " + abs_path.string());
  }

  TSNode root = ts_tree_root_node(res.tstree.get());

  if (ts_node_has_error(root)) {
    throw errors::extraction_error("syntax errors in " + abs_path.string());
  }

  const std::string module = module_name(abs_path);
  DeclarationsCache declarations;
  std::unordered_map<std::uint32_t, NodeId> local_defs;
  std::unordered_set<std::uint32_t> binding_names;

  walk_preorder(root, [&](TSNode n) {
    if (!ts_node_is_named(n))
      return true;

    std::string_view t = ts_node_type(n);

    if (t == "class_definition") {
      auto n_name = child_by_field(n, "name");
      NodeId local = res.nodes.size();
      res.nodes.push_back(
          make_node(n, n_name, NodeKind::Class, source, module));
      local_defs.emplace(ts_node_start_byte(n), local);
      binding_names.insert(ts_node_start_byte(n_name));
      append_inherit_refs(n, local, source, res);
    }

    else if (t == "function_definition") {
      auto n_name = child_by_field(n, "name");
      NodeId local = res.nodes.size();
      res.nodes.push_back(
          make_node(n, n_name, function_kind(n), source, module));
      local_defs.emplace(ts_node_start_byte(n), local);
      binding_names.insert(ts_node_start_byte(n_name));

      TSNode return_type = child_by_field(n, "return_type");

      if (!ts_node_is_null(return_type)) {
        std::string target = trimmed_text(return_type, source);

        if (!target.empty())
          res.return_types.push_back({
              .node_local = local,
              .target = std::move(target),
              .is_annotation = true,
          });
      }

      append_function_parameters(n, local, source, module, res.nodes,
                                 &binding_names, res.parameter_bindings);
    }

    else if (t == "assignment" || t == "augmented_assignment") {
      TSNode left = child_by_field(n, "left");
      auto prefix_for = [&](TSNode, std::string_view name) {
        return binding_prefix(n, name, source, module, declarations);
      };

      const NodeId before = res.nodes.size();
      append_binding_nodes(left, n, NodeKind::Variable, source, res.nodes,
                           prefix_for, &binding_names);
      const NodeId created =
          res.nodes.size() == before + 1 ? before : kInvalidNodeId;

      if (t == "assignment") {
        TSNode right = child_by_field(n, "right");

        // Chained assignments (a = b = X) bind the outer target to the
        // innermost right-hand side as well; the nested assignments are still
        // visited separately by the tree walk.
        TSNode value = right;

        while (!ts_node_is_null(value) &&
               ts_node_type(value) == std::string_view("assignment"))
          value = child_by_field(value, "right");

        const TSNode annotation = child_by_field(n, "type");
        bool has_target = false;

        if (!ts_node_is_null(value))
          has_target = append_binding_fact(n, left, value, source, local_defs,
                                           created, res);

        if (!ts_node_is_null(left) &&
            ts_node_type(left) == std::string_view("attribute")) {
          const TSNode object = child_by_field(left, "object");
          const TSNode attribute = child_by_field(left, "attribute");

          if (!ts_node_is_null(object) && !ts_node_is_null(attribute)) {
            bool is_call = false;
            std::optional<std::string> target;

            if (!ts_node_is_null(value))
              target = expression_target(value, source, is_call);

            if ((!target || target->empty()) && !ts_node_is_null(annotation)) {
              target = trimmed_text(annotation, source);
              is_call = false;
            }

            if (target && !target->empty()) {
              res.property_assignments.push_back({
                  .scope_local = nearest_local_definition(n, local_defs),
                  .receiver = trimmed_text(object, source),
                  .property = trimmed_text(attribute, source),
                  .target = std::move(*target),
                  .is_call = is_call,
                  .is_new = false,
              });
            }
          }
        } else if (!has_target && !ts_node_is_null(annotation)) {
          auto name = simple_binding_name(left, source);

          if (name) {
            const EdgeLocation location = edge_location(annotation);
            res.bindings.push_back({
                .scope_local = nearest_local_definition(n, local_defs),
                .node_local = created,
                .name = std::move(*name),
                .target = trimmed_text(annotation, source),
                .is_call = false,
                .is_new = false,
                .location = location,
                .default_snippet =
                    get_default_snippet(source, location.line, location.line),
            });
          }
        }
      }
    }

    else if (t == "for_statement") {
      TSNode left = child_by_field(n, "left");
      auto prefix_for = [&](TSNode, std::string_view name) {
        return binding_prefix(n, name, source, module, declarations);
      };

      append_binding_nodes(left, n, NodeKind::Variable, source, res.nodes,
                           prefix_for, &binding_names);
    }

    else if (t == "as_pattern" || t == "except_clause") {
      TSNode alias = child_by_field(n, "alias");
      auto prefix_for = [&](TSNode, std::string_view name) {
        return binding_prefix(n, name, source, module, declarations);
      };

      const NodeId before = res.nodes.size();
      append_binding_nodes(alias, n, NodeKind::Variable, source, res.nodes,
                           prefix_for, &binding_names);
      const NodeId created =
          res.nodes.size() == before + 1 ? before : kInvalidNodeId;

      if (t == "as_pattern") {
        TSNode value{};
        const std::uint32_t count = ts_node_child_count(n);

        for (std::uint32_t i = 0; i < count; ++i) {
          const TSNode child = ts_node_child(n, i);

          if (ts_node_is_named(child) && !ts_node_eq(child, alias)) {
            value = child;
            break;
          }
        }

        if (!ts_node_is_null(value))
          append_binding_fact(n, alias, value, source, local_defs, created,
                              res);
      }
    }

    else if (t == "named_expression") {
      TSNode name = child_by_field(n, "name");
      auto prefix_for = [&](TSNode, std::string_view name) {
        return binding_prefix(n, name, source, module, declarations);
      };

      append_binding_nodes(name, n, NodeKind::Variable, source, res.nodes,
                           prefix_for, &binding_names);
    }

    else if (t == "type_alias_statement") {
      TSNode left = child_by_field(n, "left");
      TSNode name = find_first_of_type(left, "identifier");
      auto prefix_for = [&](TSNode, std::string_view name) {
        return binding_prefix(n, name, source, module, declarations);
      };

      append_binding_nodes(name, n, NodeKind::Variable, source, res.nodes,
                           prefix_for, &binding_names);
    }

    else if (t == "return_statement") {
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

        if (auto target = expression_target(expression, source, is_call)) {
          const NodeId source_local = nearest_local_definition(n, local_defs);

          if (source_local != kInvalidNodeId) {
            res.return_types.push_back({
                .node_local = source_local,
                .target = std::move(*target),
                .is_call = is_call,
                .is_new = false,
                .is_annotation = false,
            });
          }
        }
      }
    }

    else if (t == "call") {
      append_call_ref(n, source, local_defs, res);
    }

    else if (t == "import_statement" || t == "import_from_statement") {
      append_import_facts(n, source, nearest_local_definition(n, local_defs),
                          res);
    }

    return true;
  });

  append_reference_refs(root, source, local_defs, binding_names, res);
  append_local_edges(res);

  return res;
}

} // namespace qdcg::core::lang::ts
