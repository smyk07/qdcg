#include "core/graph.hpp"
#include "core/indexer.hpp"
#include "core/ipc.hpp"
#include "core/manifest.hpp"
#include "core/query_engine.hpp"
#include "core/snapshot.hpp"
#include "core/utils.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

namespace {

struct WorkerState {

public:
  enum class LogKind : uint8_t {
    Warn,
    Err,
    Log,
  };

  std::string_view log_kind_str(LogKind k) {
    switch (k) {
    case LogKind::Warn:
      return "WARN";
    case LogKind::Err:
      return "ERR";
    case LogKind::Log:
    default:
      return "LOG";
    }
  }

  template <typename... Args>
  void log(LogKind k, std::format_string<Args...> fmt,
           Args &&...args) noexcept {
    auto now = std::chrono::floor<std::chrono::seconds>(
        std::chrono::system_clock::now());
    auto time_str = std::format("{:%H::%M::%S}", now);

    auto msg = std::format(fmt, std::forward<Args>(args)...);

    std::filesystem::path logfile_path = repo_root / ".qdcg" / "worker.logs";

    if (logfile_path.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(logfile_path.parent_path(), ec);
      if (ec)
        return;
    }

    std::ofstream logfile(logfile_path, std::ios::app);
    if (!logfile)
      return;

    std::println(logfile, "[{}] [{}] {}", time_str, log_kind_str(k), msg);
  }

private:
  std::filesystem::path repo_root;
  std::unique_ptr<qdcg::core::Graph> graph;

  std::unique_ptr<qdcg::core::Graph> empty_graph() {
    auto empty = std::make_unique<qdcg::core::Graph>();
    empty->build_indexes();
    return empty;
  }

  std::unique_ptr<qdcg::core::Graph> load_latest_snapshot() noexcept {
    try {
      const auto qdcg_dir = repo_root / ".qdcg";
      qdcg::core::Manifest manifest{qdcg_dir / "manifest.json"};

      if (manifest.snapshots.empty()) {
        log(LogKind::Warn, "no snapshot found; run `qdcg index`");
        return empty_graph();
      }

      auto snapshot =
          qdcg::core::snapshot_path(qdcg_dir, manifest.snapshots.front());
      return std::make_unique<qdcg::core::Graph>(
          qdcg::core::snapshot_load(snapshot));
    } catch (const std::exception &e) {
      log(LogKind::Err, "failed to load snapshot: {}", e.what());
      return empty_graph();
    }
  }

public:
  std::filesystem::path endpoint_file;
  int idle_timeout_seconds = 60 * 5;

  explicit WorkerState(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
      std::string_view arg = argv[i];

      if (arg == "--repo-root" && i + 1 < argc) {
        repo_root = argv[++i];
      }

      else if (arg == "--endpoint-file" && i + 1 < argc) {
        endpoint_file = argv[++i];
      }

      else if (arg == "--idle-timeout" && i + 1 < argc) {
        idle_timeout_seconds = std::stoi(argv[++i]);
      }

      else if (arg == "--help" || arg == "-h") {
        std::println("NOT TO BE USED DIRECTLY, USE THE `qdcg` CLI INSTEAD.");
        std::println("usage: {} --repo-root PATH --endpoint-file PATH "
                     "[--idle-timeout SECONDS]",
                     argv[0]);
        std::exit(0);
      }

      else {
        std::println(stderr, "unknown argument: {}", arg);
        std::exit(2);
      }
    }

    if (repo_root.empty()) {
      std::println(stderr, "missing required --repo-root PATH");
      std::exit(2);
    }

    if (endpoint_file.empty()) {
      std::println(stderr, "missing required --endpoint-file PATH");
      std::exit(2);
    }

    if (idle_timeout_seconds < 0) {
      std::println(stderr, "--idle-timeout must be >= 0");
      std::exit(2);
    }

    graph = load_latest_snapshot();

    std::thread([this]() { log(LogKind::Log, "Worker Started..."); }).detach();
  }

  qdcg::core::ipc::Reply
  handle_request(const qdcg::core::ipc::Request &request) {
    const std::string op = request.body.value("op", std::string{});

    nlohmann::json body{{"status", true}};
    bool stop = false;

    if (op == "ping") {
      body["results"] = {
          {"pong", true},
          {"requests", request.sequence},
      };
    }

    else if (op == "status") {
      body["results"] = {
          {"requests", request.sequence},
          {"format_version", qdcg::core::kFormatVersion},
      };
    }

    else if (op == "shutdown") {
      body["results"] = {
          {"requests", request.sequence},
      };
      stop = true;
    }

    else if (op == "index") {
      auto opts = qdcg::core::IndexOptions{
          repo_root, repo_root / ".qdcg",
          qdcg::core::utils::current_git_head(repo_root)};

      auto update = qdcg::core::build_incremental(opts);
      auto r = qdcg::core::commit_snapshot(opts, update.graph, update.result);

      if (r.status == qdcg::core::BuildStatus::Failed) {
        body = {
            {"status", false},
            {"error", r.error},
        };
      } else {
        graph = std::make_unique<qdcg::core::Graph>(std::move(update.graph));

        std::string_view status;

        if (r.status == qdcg::core::BuildStatus::Built ||
            r.status == qdcg::core::BuildStatus::BuiltWithWarnings) {
          status = "built";
        } else if (r.status == qdcg::core::BuildStatus::Unchanged ||
                   r.status == qdcg::core::BuildStatus::UnchangedWithWarnings) {
          status = "up-to-date";
        } else if (r.status == qdcg::core::BuildStatus::Reindexed ||
                   r.status == qdcg::core::BuildStatus::ReindexedWithWarnings) {
          status = "re-indexed";
        }

        auto warnings = [&r]() -> std::optional<nlohmann::json> {
          if (!r.warnings.empty()) {
            nlohmann::json warr = nlohmann::json::array();
            for (const auto &w : r.warnings) {
              warr.push_back({
                  {"path", w.path},
                  {"message", w.message},
              });
            }
            return warr;
          }

          return std::nullopt;
        }();

        body["results"] = {
            {"index_status", status},
            {"snapshot_path", r.snapshot_filename},
        };

        if (warnings.has_value())
          body["results"]["warnings"] = warnings;
      }
    }

    else if (op == "query") {
      qdcg::core::QueryRequest req{
          request.body.value("qop", std::string{}),
          request.body.value("symbol", std::string{}),
          request.body.value("context", int64_t{0}),
      };

      auto res = qdcg::core::QueryEngine(*graph).exec_query(req);

      if (res.value("status", false)) {
        body["results"] = res["results"];
      } else {
        body = {
            {"status", false},
            {"error", res.value("error", std::string{"query failed"})},
        };
      }
    }

    else {
      body = {
          {"status", false},
          {"error", "unknown op: " + op},
      };
    }

    return {std::move(body), stop};
  }
}; // namespace

} // namespace

int main(int argc, char **argv) {
  WorkerState s{argc, argv};

  try {
    qdcg::core::ipc::IPC ipc{s.endpoint_file, s.idle_timeout_seconds};
    ipc.serve(std::bind_front(&WorkerState::handle_request, &s));

    s.log(WorkerState::LogKind::Log, "Worker Exiting...");
    return 0;
  }

  catch (const std::exception &e) {
    s.log(WorkerState::LogKind::Err, "{}", e.what());
    std::println(stderr, "worker: {}", e.what());
    return 1;
  }
}
