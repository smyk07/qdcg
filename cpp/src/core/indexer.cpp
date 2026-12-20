#include "core/indexer.hpp"
#include "core/errors.hpp"
#include "core/graph.hpp"
#include "core/lang/languages.hpp"
#include "core/manifest.hpp"
#include "core/merkle.hpp"
#include "core/snapshot.hpp"

#include "core/lang/ts/tsextractor.hpp"

#include <filesystem>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <format>
#include <fstream>
#include <queue>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace qdcg::core {

namespace {

std::string sha256_file(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return "";

  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                              EVP_MD_CTX_free);
  if (!ctx)
    return "";

  if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
    return "";

  char buf[8192];
  while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
    if (EVP_DigestUpdate(ctx.get(), buf,
                         static_cast<std::size_t>(in.gcount())) != 1)
      return "";
  }

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int hash_len = 0;
  if (EVP_DigestFinal_ex(ctx.get(), hash, &hash_len) != 1)
    return "";

  static constexpr char hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(hash_len * 2);

  for (unsigned int i = 0; i < hash_len; ++i) {
    out.push_back(hex[hash[i] >> 4]);
    out.push_back(hex[hash[i] & 0xF]);
  }

  return out;
}

std::uint64_t count_lines(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return 0;

  std::uint64_t count = 0;
  std::string line;

  while (std::getline(in, line))
    ++count;

  return count;
}

bool should_skip(const std::string &rel) {
  static constexpr std::string_view dirs[] = {
      ".qdcg/", "__pycache__/", ".git/", ".venv/", "venv/",
      "env/",   ".env/",        ".tox/", "build/",
  };

  for (auto d : dirs) {
    if (rel.starts_with(d))
      return true;

    if (rel.find("/" + std::string(d)) != std::string::npos)
      return true;
  }

  return false;
}

std::vector<std::size_t> semantic_order(
    const std::vector<std::string> &paths,
    const std::vector<const std::vector<lang::ts::RawImport> *> &imports,
    const std::vector<std::string> &errors,
    const std::vector<std::uint8_t> &resolve_semantics) {
  namespace fs = std::filesystem;

  const std::size_t n = paths.size();
  std::unordered_map<std::string, std::size_t> index_by_path;

  for (std::size_t i = 0; i < n; ++i)
    index_by_path.emplace(paths[i], i);

  std::vector<std::vector<std::size_t>> deps(n);
  std::vector<std::size_t> indegree(n, 0);

  for (std::size_t i = 0; i < n; ++i) {
    if (!resolve_semantics[i] || !errors[i].empty() || !imports[i])
      continue;

    std::unordered_set<std::size_t> targets;
    const fs::path base = fs::path(paths[i]).parent_path();

    for (const auto &import : *imports[i]) {
      if (import.module.empty() || import.module.front() != '.')
        continue;

      const fs::path joined =
          (base / fs::path(import.module)).lexically_normal();
      std::string normalized = joined.generic_string();

      if (normalized == ".")
        normalized.clear();

      if (normalized == ".." || normalized.starts_with("../"))
        continue;

      std::vector<std::string> candidates;
      candidates.push_back(normalized);

      if (!normalized.ends_with(".js") && !normalized.ends_with(".jsx")) {
        candidates.push_back(normalized + ".js");
        candidates.push_back(normalized + ".jsx");
        candidates.push_back(normalized + "/index.js");
        candidates.push_back(normalized + "/index.jsx");
      }

      for (const std::string &candidate : candidates) {
        auto it = index_by_path.find(candidate);

        if (it != index_by_path.end() && it->second != i &&
            resolve_semantics[it->second] && errors[it->second].empty()) {
          targets.insert(it->second);
          break;
        }
      }
    }

    for (std::size_t target : targets) {
      deps[i].push_back(target);
      ++indegree[target];
    }
  }

  std::priority_queue<std::size_t, std::vector<std::size_t>,
                      std::greater<std::size_t>>
      ready;

  for (std::size_t i = 0; i < n; ++i) {
    if (resolve_semantics[i] && errors[i].empty() && indegree[i] == 0)
      ready.push(i);
  }

  std::vector<std::size_t> order;
  std::vector<std::uint8_t> seen(n, 0);
  order.reserve(n);

  while (!ready.empty()) {
    const std::size_t i = ready.top();
    ready.pop();

    if (seen[i])
      continue;

    seen[i] = 1;
    order.push_back(i);

    for (std::size_t target : deps[i]) {
      if (indegree[target] > 0 && --indegree[target] == 0 && !seen[target])
        ready.push(target);
    }
  }

  for (std::size_t i = 0; i < n; ++i) {
    if (resolve_semantics[i] && errors[i].empty() && !seen[i])
      order.push_back(i);
  }

  return order;
}

void begin_semantic_passes(const std::filesystem::path &repo) {
  for (const Lang language : {Lang::Python, Lang::JavaScript}) {
    if (auto extractor = lang::ts::make_extractor(language, repo))
      extractor->begin_semantic_pass();
  }
}

std::vector<std::filesystem::path>
get_source_files(const std::filesystem::path &repo) {
  namespace fs = std::filesystem;

  std::vector<fs::path> files;

  for (const auto &entry : fs::recursive_directory_iterator(
           repo, fs::directory_options::skip_permission_denied)) {
    if (!entry.is_regular_file())
      continue;

    if (!lang::is_supported_file(entry.path().extension().string()))
      continue;

    auto rel = fs::relative(entry.path(), repo).generic_string();
    if (should_skip(rel))
      continue;

    files.push_back(entry.path());
  }

  std::sort(files.begin(), files.end());

  return files;
}

Graph build_graph_from_repo(const std::filesystem::path &repo,
                            std::vector<IndexWarning> &warnings) {
  namespace fs = std::filesystem;

  auto files = get_source_files(repo);

  std::vector<std::string> hashes(files.size());
  std::vector<std::uint64_t> line_counts(files.size());

  for (std::size_t i = 0; i < files.size(); ++i) {
    hashes[i] = sha256_file(files[i]);
    line_counts[i] = count_lines(files[i]);
  }

  std::vector<lang::ts::SynResult> per_file_syn(files.size());
  std::vector<std::string> per_file_errors(files.size());

  const unsigned n_threads = std::max(1u, std::thread::hardware_concurrency());
  std::atomic<std::size_t> next{0};

  auto worker = [&] {
    while (true) {
      std::size_t i = next.fetch_add(1);

      if (i >= files.size())
        break;

      auto extractor = lang::ts::make_extractor_for(repo, files[i]);

      if (!extractor)
        continue;

      try {
        per_file_syn[i] = extractor->extract_syn(files[i]);
      } catch (const std::exception &e) {
        per_file_errors[i] = e.what();
      }
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(n_threads - 1);

  for (unsigned t = 1; t < n_threads; ++t)
    threads.emplace_back(worker);

  worker();

  for (auto &t : threads)
    t.join();

  Graph g;

  std::vector<FileId> file_ids(files.size());
  std::vector<NodeId> per_file_base(files.size(), kInvalidNodeId);
  file_ids.reserve(files.size());

  for (std::size_t i = 0; i < files.size(); ++i) {
    const auto rel_path = fs::relative(files[i], repo).generic_string();

    const FileId fid = g.add_file({
        .path = rel_path,
        .sha256 = std::move(hashes[i]),
        .language = lang::lang_from_extension(files[i].extension().string()),
    });

    const NodeId nid = g.add_node({
        .kind = NodeKind::File,
        .name = files[i].filename().string(),
        .qualified_name = rel_path,
        .file_id = fid,
        .start_line = 1,
        .end_line = line_counts[i],
    });

    if (fid != nid)
      throw errors::invariant_violation(
          "build_graph_from_repo: file/node id drift at " + rel_path);

    file_ids[i] = fid;
  }
  for (std::size_t i = 0; i < files.size(); ++i) {
    if (!per_file_errors[i].empty()) {
      warnings.push_back({
          .path = fs::relative(files[i], repo).generic_string(),
          .message = per_file_errors[i],
      });
      continue;
    }

    const NodeId base = g.nodes.size();
    per_file_base[i] = base;

    for (auto &n : per_file_syn[i].nodes) {
      n.file_id = file_ids[i];
      const NodeId nid = g.add_node(n);
      g.add_edge({.src = file_ids[i], .dst = nid, .kind = EdgeKind::Contains});
    }

    for (const auto &e : per_file_syn[i].local_edges) {
      g.add_edge({
          .src = base + e.src_local,
          .dst = base + e.dst_local,
          .kind = e.kind,
      });
    }
  }

  g.build_indexes();

  std::vector<std::uint8_t> all_semantics(files.size(), 0);

  for (std::size_t i = 0; i < files.size(); ++i) {
    if (per_file_errors[i].empty())
      all_semantics[i] = 1;
  }

  std::vector<std::string> semantic_paths;
  semantic_paths.reserve(files.size());
  std::vector<const std::vector<lang::ts::RawImport> *> semantic_imports;
  semantic_imports.reserve(files.size());

  for (std::size_t i = 0; i < files.size(); ++i) {
    semantic_paths.push_back(fs::relative(files[i], repo).generic_string());
    semantic_imports.push_back(&per_file_syn[i].imports);
  }

  const auto semantics = semantic_order(semantic_paths, semantic_imports,
                                        per_file_errors, all_semantics);
  begin_semantic_passes(repo);

  for (std::size_t i : semantics) {
    if (!per_file_errors[i].empty())
      continue;

    auto extractor = lang::ts::make_extractor_for(repo, files[i]);

    if (!extractor)
      continue;

    try {
      const auto sema = extractor->extract_sema(g, files[i], per_file_syn[i]);

      for (const auto &e : sema.edges) {
        const NodeId src = e.src_local == kInvalidNodeId
                               ? file_ids[i]
                               : per_file_base[i] + e.src_local;

        if (src >= g.nodes.size() || e.dst >= g.nodes.size())
          continue;

        g.add_edge({.src = src,
                    .dst = e.dst,
                    .kind = e.kind,
                    .location = e.location,
                    .default_snippet = e.default_snippet});
      }
    } catch (const std::exception &e) {
      warnings.push_back({
          .path = fs::relative(files[i], repo).generic_string(),
          .message = e.what(),
      });
    }
  }

  return g;
}

std::string now_iso8601() {
  auto now = std::chrono::floor<std::chrono::seconds>(
      std::chrono::system_clock::now());
  return std::format("{:%Y-%m-%dT%H:%M:%SZ}", now);
}

struct FileScan {
  std::string sha256;
  std::uint64_t line_count = 0;
};

FileScan scan_file(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return FileScan{"", 0};

  std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(),
                                                              EVP_MD_CTX_free);
  if (!ctx)
    return FileScan{"", 0};
  if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1)
    return FileScan{"", 0};

  FileScan result;
  char buf[8192];

  while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
    std::size_t n = static_cast<std::size_t>(in.gcount());

    if (EVP_DigestUpdate(ctx.get(), buf, n) != 1)
      return FileScan{"", 0};

    for (std::size_t i = 0; i < n; ++i) {
      if (buf[i] == '\n')
        ++result.line_count;
    }
  }

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int hash_len = 0;
  if (EVP_DigestFinal_ex(ctx.get(), hash, &hash_len) != 1)
    return FileScan{"", 0};

  static constexpr char hex[] = "0123456789abcdef";
  result.sha256.reserve(hash_len * 2);

  for (unsigned int i = 0; i < hash_len; ++i) {
    result.sha256.push_back(hex[hash[i] >> 4]);
    result.sha256.push_back(hex[hash[i] & 0xF]);
  }

  return result;
}

BuildStatus status_with_warnings(BuildStatus status) {
  switch (status) {
  case BuildStatus::Built:
    return BuildStatus::BuiltWithWarnings;
  case BuildStatus::Reindexed:
    return BuildStatus::ReindexedWithWarnings;
  case BuildStatus::Unchanged:
    return BuildStatus::UnchangedWithWarnings;
  default:
    return status;
  }
}

BuildStatus base_status(BuildStatus status) {
  switch (status) {
  case BuildStatus::BuiltWithWarnings:
    return BuildStatus::Built;
  case BuildStatus::ReindexedWithWarnings:
    return BuildStatus::Reindexed;
  case BuildStatus::UnchangedWithWarnings:
    return BuildStatus::Unchanged;
  default:
    return status;
  }
}

IndexResult commit_graph(const IndexOptions &opts, const Graph &graph,
                         Manifest manifest, BuildStatus success_status,
                         BuildStatus unchanged_status,
                         std::vector<IndexWarning> warnings) {
  const std::string merkle = merkle_root(graph.files);
  const auto filename = snapshot_filename_from_merkle(merkle);
  const auto snap_path = snapshot_path(opts.qdcg_dir, filename.string());
  const auto manifest_path = opts.qdcg_dir / "manifest.json";

  if (!manifest.snapshots.empty() &&
      manifest.snapshots.front() == filename.string()) {
    manifest.git_head = opts.git_head;
    manifest.save(manifest_path);

    return IndexResult{
        .status = warnings.empty() ? unchanged_status
                                   : status_with_warnings(unchanged_status),
        .snapshot_filename = filename.string(),
        .warnings = std::move(warnings),
    };
  }

  snapshot_save(graph, snap_path);

  manifest.format_version = kFormatVersion;
  manifest.git_head = opts.git_head;
  manifest.merkle_root = merkle;
  manifest.built_at = now_iso8601();
  manifest.snapshots.insert(manifest.snapshots.begin(), filename.string());

  {
    auto it = manifest.snapshots.begin() + 1;

    while (it != manifest.snapshots.end()) {
      if (*it == filename.string())
        it = manifest.snapshots.erase(it);
      else
        ++it;
    }
  }

  while (manifest.snapshots.size() > 3) {
    auto stale = manifest.snapshots.back();
    manifest.snapshots.pop_back();
    std::error_code ec;
    std::filesystem::remove(snapshot_path(opts.qdcg_dir, stale), ec);
  }

  manifest.save(manifest_path);

  return IndexResult{
      .status = warnings.empty() ? success_status
                                 : status_with_warnings(success_status),
      .snapshot_filename = filename.string(),
      .warnings = std::move(warnings),
  };
}

struct RepoScan {
  std::vector<std::filesystem::path> paths;
  std::vector<FileRecord> records;
  std::vector<FileScan> scans;
};

RepoScan scan_repository(const std::filesystem::path &repo) {
  namespace fs = std::filesystem;

  RepoScan out;
  out.paths = get_source_files(repo);
  out.scans.resize(out.paths.size());
  out.records.reserve(out.paths.size());

  for (std::size_t i = 0; i < out.paths.size(); ++i) {
    out.scans[i] = scan_file(out.paths[i]);

    out.records.push_back({
        .path = fs::relative(out.paths[i], repo).generic_string(),
        .sha256 = out.scans[i].sha256,
        .language =
            lang::lang_from_extension(out.paths[i].extension().string()),
    });
  }

  return out;
}

struct ExtractionBatch {
  std::vector<lang::ts::SynResult> syn;
  std::vector<std::string> errors;
};

void extract_syntax(const std::filesystem::path &repo, const RepoScan &scan,
                    std::vector<std::uint8_t> &needed, ExtractionBatch &batch) {
  batch.syn.resize(scan.paths.size());
  batch.errors.resize(scan.paths.size());

  const unsigned n_threads = std::max(1u, std::thread::hardware_concurrency());
  std::atomic<std::size_t> next{0};

  auto worker = [&] {
    while (true) {
      std::size_t i = next.fetch_add(1);

      if (i >= scan.paths.size())
        break;

      if (!needed[i])
        continue;

      needed[i] = 0;

      auto extractor = lang::ts::make_extractor_for(repo, scan.paths[i]);

      if (!extractor)
        continue;

      try {
        batch.syn[i] = extractor->extract_syn(scan.paths[i]);
      } catch (const std::exception &e) {
        batch.errors[i] = e.what();
      }
    }
  };

  std::vector<std::thread> threads;
  threads.reserve(n_threads - 1);

  for (unsigned t = 1; t < n_threads; ++t)
    threads.emplace_back(worker);

  worker();

  for (auto &t : threads)
    t.join();
}

std::vector<FileId> add_file_nodes(Graph &graph, const RepoScan &scan) {
  std::vector<FileId> file_ids(scan.paths.size());

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    const FileId fid = graph.add_file(scan.records[i]);

    const NodeId nid = graph.add_node({
        .kind = NodeKind::File,
        .name = scan.paths[i].filename().string(),
        .qualified_name = scan.records[i].path,
        .file_id = fid,
        .start_line = 1,
        .end_line = scan.scans[i].line_count,
    });

    if (fid != nid)
      throw errors::invariant_violation(
          "add_file_nodes: file/node id drift at " + scan.records[i].path);

    file_ids[i] = fid;
  }

  return file_ids;
}

NodeId add_syn_nodes(Graph &graph, FileId file_id, lang::ts::SynResult &syn) {
  const NodeId base = graph.nodes.size();

  for (auto &node : syn.nodes) {
    node.file_id = file_id;
    const NodeId nid = graph.add_node(node);
    graph.add_edge({.src = file_id, .dst = nid, .kind = EdgeKind::Contains});
  }

  for (const auto &edge : syn.local_edges) {
    graph.add_edge({
        .src = base + edge.src_local,
        .dst = base + edge.dst_local,
        .kind = edge.kind,
    });
  }

  return base;
}

NodeId copy_old_file_nodes(
    Graph &graph, const Graph &old_graph, FileId old_file_id,
    FileId new_file_id,
    const std::unordered_map<FileId, std::vector<const Node *>> &nodes_by_file,
    const std::unordered_map<FileId, std::vector<EdgeId>> &local_edges_by_file,
    std::unordered_map<NodeId, NodeId> &old_to_new) {
  const NodeId base = graph.nodes.size();

  auto nodes_it = nodes_by_file.find(old_file_id);

  if (nodes_it != nodes_by_file.end()) {
    for (const Node *old_node : nodes_it->second) {
      Node copy = *old_node;
      copy.file_id = new_file_id;

      const NodeId new_id = graph.add_node(std::move(copy));
      old_to_new.emplace(old_node->id, new_id);
      graph.add_edge(
          {.src = new_file_id, .dst = new_id, .kind = EdgeKind::Contains});
    }
  }

  auto edges_it = local_edges_by_file.find(old_file_id);

  if (edges_it != local_edges_by_file.end()) {
    for (EdgeId eid : edges_it->second) {
      const Edge &edge = old_graph.edges[eid];
      auto src = old_to_new.find(edge.src);
      auto dst = old_to_new.find(edge.dst);

      if (src != old_to_new.end() && dst != old_to_new.end()) {
        graph.add_edge({
            .src = src->second,
            .dst = dst->second,
            .kind = edge.kind,
        });
      }
    }
  }

  return base;
}

std::unordered_map<FileId, std::vector<EdgeId>>
group_local_edges(const Graph &graph) {
  std::unordered_map<FileId, std::vector<EdgeId>> out;

  for (EdgeId eid = 0; eid < graph.edges.size(); ++eid) {
    const Edge &edge = graph.edges[eid];

    if (edge.kind != EdgeKind::Contains)
      continue;

    const Node *src = graph.node(edge.src);

    if (!src || src->kind == NodeKind::File)
      continue;

    out[src->file_id].push_back(eid);
  }

  return out;
}

std::unordered_map<FileId, std::vector<EdgeId>>
group_semantic_edges(const Graph &graph) {
  std::unordered_map<FileId, std::vector<EdgeId>> out;

  for (EdgeId eid = 0; eid < graph.edges.size(); ++eid) {
    const Edge &edge = graph.edges[eid];

    if (edge.kind == EdgeKind::Contains)
      continue;

    const Node *src = graph.node(edge.src);

    if (!src)
      continue;

    out[src->file_id].push_back(eid);
  }

  return out;
}

using SymbolSet = std::multiset<std::pair<NodeKind, std::string>>;

SymbolSet symbols_of(const lang::ts::SynResult &syn) {
  SymbolSet out;

  for (const Node &node : syn.nodes)
    out.emplace(node.kind, node.qualified_name);

  return out;
}

SymbolSet symbols_of(const std::vector<const Node *> &nodes) {
  SymbolSet out;

  for (const Node *node : nodes)
    out.emplace(node->kind, node->qualified_name);

  return out;
}

} // namespace

IndexResult commit_snapshot(const IndexOptions &opts, const Graph &graph,
                            const IndexResult &build_result) {
  if (build_result.status == BuildStatus::Failed)
    return build_result;

  Manifest manifest{opts.qdcg_dir / "manifest.json"};

  BuildStatus success_status = base_status(build_result.status);

  if (success_status == BuildStatus::Unchanged)
    success_status = BuildStatus::Reindexed;

  return commit_graph(opts, graph, std::move(manifest), success_status,
                      BuildStatus::Unchanged, build_result.warnings);
}

IndexUpdate build_full(const IndexOptions &opts) {
  std::error_code ec;
  std::filesystem::create_directories(opts.qdcg_dir, ec);
  if (ec)
    return IndexUpdate{
        .result =
            IndexResult{.status = BuildStatus::Failed,
                        .error = "cannot create " + opts.qdcg_dir.string() +
                                 ": " + ec.message(),
                        .warnings = {}},
        .graph = {},
    };

  std::vector<IndexWarning> warnings;
  Graph graph = build_graph_from_repo(opts.repo, warnings);
  graph.build_indexes();

  return IndexUpdate{
      .result =
          IndexResult{
              .status = warnings.empty() ? BuildStatus::Built
                                         : BuildStatus::BuiltWithWarnings,
              .warnings = std::move(warnings),
          },
      .graph = std::move(graph),
  };
}

IndexUpdate build_incremental(const IndexOptions &opts) {
  namespace fs = std::filesystem;

  std::error_code ec;
  fs::create_directories(opts.qdcg_dir, ec);
  if (ec)
    return IndexUpdate{
        .result =
            IndexResult{.status = BuildStatus::Failed,
                        .error = "cannot create " + opts.qdcg_dir.string(),
                        .warnings = {}},
        .graph = {},
    };

  const auto manifest_path = opts.qdcg_dir / "manifest.json";
  Manifest manifest;
  Graph old_graph;

  if (fs::exists(manifest_path)) {
    manifest = Manifest(manifest_path);

    if (!manifest.snapshots.empty()) {
      auto old_path = snapshot_path(opts.qdcg_dir, manifest.snapshots.front());
      old_graph = snapshot_load(old_path);
    }
  }

  if (manifest.snapshots.empty())
    return build_full(opts);

  RepoScan scan = scan_repository(opts.repo);
  auto changes = diff_files(old_graph.files, scan.records);

  if (changes.empty()) {
    return IndexUpdate{
        .result = IndexResult{.status = BuildStatus::Unchanged,
                              .snapshot_filename = manifest.snapshots.front(),
                              .warnings = {}},
        .graph = std::move(old_graph),
    };
  }

  std::unordered_set<std::string> changed_paths;
  std::unordered_set<std::string> changed_or_removed_paths;
  std::unordered_map<std::string, std::size_t> new_index_by_path;
  bool global_fallback = false;

  for (std::size_t i = 0; i < scan.records.size(); ++i)
    new_index_by_path[scan.records[i].path] = i;

  for (const auto &change : changes) {
    const std::string path = change.path.generic_string();
    changed_or_removed_paths.insert(path);

    if (change.kind != FileChange::Kind::Removed)
      changed_paths.insert(path);

    if (change.kind != FileChange::Kind::Modified) {
      global_fallback = true;
    }
  }

  std::unordered_map<FileId, std::vector<const Node *>> nodes_by_file;

  for (const auto &node : old_graph.nodes) {
    if (node.kind != NodeKind::File)
      nodes_by_file[node.file_id].push_back(&node);
  }

  const auto old_local_edges_by_file = group_local_edges(old_graph);
  const auto old_semantic_edges_by_file = group_semantic_edges(old_graph);

  std::unordered_map<std::string, FileId> old_fid_by_path;

  for (const auto &file : old_graph.files)
    old_fid_by_path[file.path] = file.id;

  ExtractionBatch extracted;

  std::vector<std::uint8_t> needed(scan.paths.size(), 0);

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    if (changed_paths.contains(scan.records[i].path))
      needed[i] = 1;
  }

  extract_syntax(opts.repo, scan, needed, extracted);

  for (const auto &change : changes) {
    if (change.kind != FileChange::Kind::Modified)
      continue;

    const std::string path = change.path.generic_string();
    const auto old_fid_it = old_fid_by_path.find(path);
    const auto new_index_it = new_index_by_path.find(path);

    if (old_fid_it == old_fid_by_path.end() ||
        new_index_it == new_index_by_path.end()) {
      global_fallback = true;
      continue;
    }

    const std::size_t i = new_index_it->second;

    if (!extracted.errors[i].empty()) {
      global_fallback = true;
      continue;
    }

    auto old_nodes_it = nodes_by_file.find(old_fid_it->second);

    static const std::vector<const Node *> empty_nodes;
    const auto &old_nodes = old_nodes_it == nodes_by_file.end()
                                ? empty_nodes
                                : old_nodes_it->second;

    if (symbols_of(old_nodes) != symbols_of(extracted.syn[i]))
      global_fallback = true;
  }

  std::unordered_set<std::string> affected_paths;

  if (global_fallback) {
    for (const auto &record : scan.records)
      affected_paths.insert(record.path);
  } else {
    affected_paths = changed_paths;

    std::unordered_map<std::string, std::vector<std::string>> outgoing;
    std::unordered_map<std::string, std::vector<std::string>> incoming;

    for (const Edge &edge : old_graph.edges) {
      if (edge.kind == EdgeKind::Contains)
        continue;

      const Node *dst = old_graph.node(edge.dst);
      const Node *src = old_graph.node(edge.src);

      if (!dst || !src)
        continue;

      const FileRecord *dst_file = old_graph.file(dst->file_id);
      const FileRecord *src_file = old_graph.file(src->file_id);

      if (!dst_file || !src_file)
        continue;

      if (src_file->path == dst_file->path)
        continue;

      outgoing[src_file->path].push_back(dst_file->path);
      incoming[dst_file->path].push_back(src_file->path);
    }

    std::vector<std::string> work(changed_or_removed_paths.begin(),
                                  changed_or_removed_paths.end());

    while (!work.empty()) {
      std::string path = std::move(work.back());
      work.pop_back();

      if (auto it = incoming.find(path); it != incoming.end()) {
        for (const std::string &dependent : it->second) {
          if (affected_paths.insert(dependent).second)
            work.push_back(dependent);
        }
      }

      if (auto it = outgoing.find(path); it != outgoing.end()) {
        for (const std::string &dependency : it->second) {
          if (affected_paths.insert(dependency).second)
            work.push_back(dependency);
        }
      }
    }
  }

  std::vector<std::uint8_t> resolve_semantics(scan.paths.size(), 0);

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    if (affected_paths.contains(scan.records[i].path))
      resolve_semantics[i] = 1;

    if (resolve_semantics[i] && !changed_paths.contains(scan.records[i].path))
      needed[i] = 1;
  }

  extract_syntax(opts.repo, scan, needed, extracted);

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    if (resolve_semantics[i] && !changed_paths.contains(scan.records[i].path) &&
        !extracted.errors[i].empty()) {
      return build_full(opts);
    }
  }

  Graph new_graph;
  const auto file_ids = add_file_nodes(new_graph, scan);

  std::unordered_map<NodeId, NodeId> old_to_new;

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    const auto old_fid_it = old_fid_by_path.find(scan.records[i].path);

    if (old_fid_it != old_fid_by_path.end()) {
      const Node *old_file_node = old_graph.node(old_fid_it->second);

      if (old_file_node && old_file_node->kind == NodeKind::File)
        old_to_new.emplace(old_fid_it->second, file_ids[i]);
    }
  }

  std::vector<NodeId> file_bases(scan.paths.size(), kInvalidNodeId);
  std::vector<IndexWarning> warnings;

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    const std::string &path = scan.records[i].path;

    if (changed_paths.contains(path)) {
      if (!extracted.errors[i].empty()) {
        warnings.push_back({.path = path, .message = extracted.errors[i]});
        continue;
      }

      file_bases[i] = add_syn_nodes(new_graph, file_ids[i], extracted.syn[i]);
      continue;
    }

    const auto old_fid_it = old_fid_by_path.find(path);

    if (old_fid_it == old_fid_by_path.end())
      continue;

    file_bases[i] = copy_old_file_nodes(
        new_graph, old_graph, old_fid_it->second, file_ids[i], nodes_by_file,
        old_local_edges_by_file, old_to_new);
  }

  new_graph.build_indexes();

  std::vector<std::string> sema_paths;
  sema_paths.reserve(scan.records.size());
  std::vector<const std::vector<lang::ts::RawImport> *> sema_imports;
  sema_imports.reserve(scan.records.size());

  for (std::size_t i = 0; i < scan.records.size(); ++i) {
    sema_paths.push_back(scan.records[i].path);
    sema_imports.push_back(&extracted.syn[i].imports);
  }

  const auto sema_order = semantic_order(sema_paths, sema_imports,
                                         extracted.errors, resolve_semantics);
  begin_semantic_passes(opts.repo);

  for (std::size_t i : sema_order) {
    if (!resolve_semantics[i] || !extracted.errors[i].empty())
      continue;

    auto extractor = lang::ts::make_extractor_for(opts.repo, scan.paths[i]);

    if (!extractor)
      continue;

    try {
      const auto sema =
          extractor->extract_sema(new_graph, scan.paths[i], extracted.syn[i]);

      for (const auto &edge : sema.edges) {
        NodeId src = kInvalidNodeId;

        if (edge.src_local == kInvalidNodeId) {
          src = file_ids[i];
        } else {
          if (file_bases[i] == kInvalidNodeId)
            continue;

          src = file_bases[i] + edge.src_local;
        }

        if (src >= new_graph.nodes.size() || edge.dst >= new_graph.nodes.size())
          continue;

        new_graph.add_edge({.src = src,
                            .dst = edge.dst,
                            .kind = edge.kind,
                            .location = edge.location,
                            .default_snippet = edge.default_snippet});
      }
    } catch (const std::exception &e) {
      warnings.push_back({.path = scan.records[i].path, .message = e.what()});
    }
  }

  for (std::size_t i = 0; i < scan.paths.size(); ++i) {
    if (resolve_semantics[i])
      continue;

    const auto old_fid_it = old_fid_by_path.find(scan.records[i].path);

    if (old_fid_it == old_fid_by_path.end())
      continue;

    const auto edges_it = old_semantic_edges_by_file.find(old_fid_it->second);

    if (edges_it == old_semantic_edges_by_file.end())
      continue;

    for (EdgeId eid : edges_it->second) {
      const Edge &edge = old_graph.edges[eid];
      const auto src = old_to_new.find(edge.src);
      const auto dst = old_to_new.find(edge.dst);

      if (src != old_to_new.end() && dst != old_to_new.end()) {
        new_graph.add_edge({
            .src = src->second,
            .dst = dst->second,
            .kind = edge.kind,
            .location = edge.location,
            .default_snippet = edge.default_snippet,
        });
      }
    }
  }

  new_graph.build_indexes();

  return IndexUpdate{
      .result =
          IndexResult{
              .status = warnings.empty() ? BuildStatus::Reindexed
                                         : BuildStatus::ReindexedWithWarnings,
              .warnings = std::move(warnings),
          },
      .graph = std::move(new_graph),
  };
}

} // namespace qdcg::core
