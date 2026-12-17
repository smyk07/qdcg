#pragma once

#include "core/graph.hpp"

#include <tree_sitter/api.h>

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

namespace qdcg::core::lang::ts {

struct Cursor {

private:
  TSTreeCursor cursor;

public:
  explicit Cursor(TSNode node) : cursor(ts_tree_cursor_new(node)) {}
  ~Cursor() { ts_tree_cursor_delete(&cursor); }

  Cursor(const Cursor &) = delete;
  Cursor &operator=(const Cursor &) = delete;
  Cursor(Cursor &&other) noexcept : cursor(other.cursor) {
    other.cursor.tree = nullptr;
  }
  Cursor &operator=(Cursor &&) = delete;

  bool goto_first_child() { return ts_tree_cursor_goto_first_child(&cursor); }
  bool goto_next_sibling() { return ts_tree_cursor_goto_next_sibling(&cursor); }
  bool goto_parent() { return ts_tree_cursor_goto_parent(&cursor); }

  bool goto_next_preorder();

  TSNode current_node() const { return ts_tree_cursor_current_node(&cursor); }
  std::string_view current_type() const;
  std::string_view current_field_name() const;

  TSFieldId current_field_id() const {
    return ts_tree_cursor_current_field_id(&cursor);
  }
};

void walk_preorder(TSNode root, std::function<bool(TSNode)> &&visit);

TSNode find_first_of_type(TSNode root, std::string_view type);

std::vector<TSNode> find_all_of_type(TSNode root, std::string_view type);

TSNode child_by_field(TSNode node, std::string_view field);

std::string_view node_text(TSNode node, std::string_view source);

std::uint64_t node_start_line(TSNode node);
std::uint64_t node_end_line(TSNode node);

EdgeLocation edge_location(TSNode node);

} // namespace qdcg::core::lang::ts
