#include "core/graph.hpp"
#include "core/indexer.hpp"
#include "core/ipc.hpp"
#include "core/query_engine.hpp"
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
#include <ranges>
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
    auto now = std::chrono::zoned_time{std::chrono::current_zone(),
                                       std::chrono::system_clock::now()};
    auto time_str = std::format(
        "{:%H::%M::%S}",
        std::chrono::floor<std::chrono::seconds>(now.get_local_time()));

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

  std::unique_ptr<qdcg::core::Graph> get_latest_graph() {
    auto opts = qdcg::core::IndexOptions{
        repo_root, repo_root / ".qdcg",
        qdcg::core::utils::current_git_head(repo_root)};

    auto idx_update = qdcg::core::build_incremental(opts);

    std::thread([iu_graph = idx_update.graph,
                 iu_res = std::move(idx_update.result), opts = std::move(opts),
                 this]() noexcept -> void {
      auto idx_r = qdcg::core::commit_snapshot(opts, iu_graph, iu_res);

      auto formatted_warnings = [&]() -> std::optional<std::string> {
        if (!idx_r.warnings.empty()) {
          return idx_r.warnings |
                 std::views::transform([](const qdcg::core::IndexWarning &w) {
                   return std::format("\t{}: {}", w.path, w.message);
                 }) |
                 std::views::join_with('\n') | std::ranges::to<std::string>();
        }

        return std::nullopt;
      }();

      switch (idx_r.status) {
      case qdcg::core::BuildStatus::Failed:
        log(LogKind::Err, "snapshot build failed");
        break;

      case qdcg::core::BuildStatus::Unchanged:
        log(LogKind::Log, "snapshot up-to-date");
        break;

      case qdcg::core::BuildStatus::Built:
        log(LogKind::Log, "snapshot built");
        break;

      case qdcg::core::BuildStatus::Reindexed:
        log(LogKind::Log, "snapshot re-indexed");
        break;

      case qdcg::core::BuildStatus::UnchangedWithWarnings:
        log(LogKind::Warn, "snapshot up-to-date with warnings: \n{}",
            *formatted_warnings);
        break;

      case qdcg::core::BuildStatus::BuiltWithWarnings:
        log(LogKind::Warn, "snapshot built with warnings: \n{}",
            *formatted_warnings);
        break;

      case qdcg::core::BuildStatus::ReindexedWithWarnings:
        log(LogKind::Warn, "snapshot re-indexed with warnings: \n{}",
            *formatted_warnings);
        break;
      }
    }).detach();

    return std::make_unique<qdcg::core::Graph>(std::move(idx_update.graph));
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

    graph = get_latest_graph();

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
      }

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

    else if (op == "query") {
      qdcg::core::QueryRequest req{
          request.body.value("qop", std::string{}),
          request.body.value("symbol", std::string{}),
          request.body.value("context", int64_t{0}),
      };

      auto g = get_latest_graph();
      auto res = qdcg::core::QueryEngine(*g).exec_query(req);

      body["results"] = res["results"];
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
