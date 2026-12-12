#include "core/graph.hpp"
#include "core/ipc.hpp"

#include <asio.hpp>
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>

namespace {

namespace fs = std::filesystem;
using namespace qdcg::core;
using namespace std::chrono_literals;

using json = nlohmann::json;
using tcp = asio::ip::tcp;

class TempDir {
public:
  TempDir() {
    std::random_device rd;
    std::mt19937_64 gen(rd());

    path_ =
        fs::temp_directory_path() / ("qdcg-ipc-test-" + std::to_string(gen()));
    fs::create_directories(path_);
  }

  TempDir(const TempDir &) = delete;
  TempDir &operator=(const TempDir &) = delete;

  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }

  [[nodiscard]] const fs::path &path() const { return path_; }

private:
  fs::path path_;
};

std::optional<json> read_json_file(const fs::path &path) {
  std::ifstream in{path};
  if (!in)
    return std::nullopt;

  try {
    json value;
    in >> value;
    return value;
  } catch (const std::exception &) {
    return std::nullopt;
  }
}

struct Endpoint {
  std::string host;
  std::uint16_t port = 0;
  std::string token;
};

Endpoint parse_endpoint(const json &value) {
  if (value.at("format_version").get<int>() != static_cast<int>(kFormatVersion))
    throw std::runtime_error("unexpected endpoint format_version");

  Endpoint endpoint{
      .host = value.value("host", std::string{"127.0.0.1"}),
      .port = static_cast<std::uint16_t>(value.at("port").get<int>()),
      .token = value.at("token").get<std::string>(),
  };

  return endpoint;
}

json send_raw(const Endpoint &endpoint, std::string_view request) {
  asio::io_context io;
  tcp::socket socket{io};
  tcp::endpoint target{asio::ip::make_address(endpoint.host), endpoint.port};

  socket.connect(target);

  std::string payload{request};
  payload.push_back('\n');

  asio::write(socket, asio::buffer(payload));

  std::string response;
  asio::read_until(socket, asio::dynamic_buffer(response), '\n');

  return json::parse(response);
}

json send_request(const Endpoint &endpoint, json request) {
  request["token"] = endpoint.token;
  return send_raw(endpoint, request.dump());
}

class TestServer {
public:
  TestServer(fs::path endpoint_file, int idle_timeout_seconds,
             ipc::IPC::Handler handler)
      : endpoint_file_(std::move(endpoint_file)),
        ipc_(endpoint_file_, idle_timeout_seconds),
        thread_([this, handler = std::move(handler)]() mutable {
          try {
            ipc_.serve(handler);
          } catch (...) {
            {
              std::lock_guard lock{mutex_};
              error_ = std::current_exception();
            }
          }

          {
            std::lock_guard lock{mutex_};
            done_ = true;
          }

          condition_.notify_all();
        }) {}

  TestServer(const TestServer &) = delete;
  TestServer &operator=(const TestServer &) = delete;

  ~TestServer() { stop(); }

  Endpoint wait_endpoint(std::chrono::milliseconds timeout = 5s) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;

    while (std::chrono::steady_clock::now() < deadline) {
      if (auto value = read_json_file(endpoint_file_))
        return parse_endpoint(*value);

      bool done = false;

      {
        std::lock_guard lock{mutex_};
        done = done_;
      }

      if (done) {
        rethrow_if_error();
        throw std::runtime_error("server exited before publishing endpoint");
      }

      std::this_thread::sleep_for(25ms);
    }

    throw std::runtime_error("timed out waiting for IPC endpoint");
  }

  bool wait_done(std::chrono::milliseconds timeout = 5s) {
    std::unique_lock lock{mutex_};
    return condition_.wait_for(lock, timeout, [this] { return done_; });
  }

  void stop() {
    ipc_.stop();

    if (thread_.joinable())
      thread_.join();
  }

  void rethrow_if_error() {
    std::lock_guard lock{mutex_};

    if (error_)
      std::rethrow_exception(error_);
  }

private:
  fs::path endpoint_file_;
  ipc::IPC ipc_;

  std::mutex mutex_;
  std::condition_variable condition_;
  bool done_ = false;
  std::exception_ptr error_;

  // Declared last so all synchronization state is initialized before the
  // server thread can touch it.
  std::jthread thread_;
};

} // namespace

TEST_CASE("IPC: ping response includes envelope and sequence") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  std::atomic<int> calls{0};

  TestServer server{endpoint_file, 0, [&calls](const ipc::Request &request) {
                      ++calls;

                      return ipc::Reply{
                          {
                              {"status", true},
                              {"results",
                               {
                                   {"pong", true},
                                   {"sequence", request.sequence},
                               }},
                          },
                          false,
                      };
                    }};

  const Endpoint endpoint = server.wait_endpoint();

  const json first = send_request(endpoint, {{"id", 7}, {"op", "ping"}});
  CHECK(first["format_version"] == kFormatVersion);
  CHECK(first["id"] == 7);
  CHECK(first["status"] == true);
  CHECK(first["results"]["pong"] == true);
  CHECK(first["results"]["sequence"] == 1);

  const json second = send_request(endpoint, {{"id", 8}, {"op", "ping"}});
  CHECK(second["id"] == 8);
  CHECK(second["results"]["sequence"] == 2);
  CHECK(calls == 2);

  server.stop();
  CHECK_FALSE(fs::exists(endpoint_file));
  server.rethrow_if_error();
}

TEST_CASE("IPC: unauthorized request is rejected before the handler") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  std::atomic<int> calls{0};

  TestServer server{endpoint_file, 0, [&calls](const ipc::Request &) {
                      ++calls;
                      return ipc::Reply{{{"status", true}}, false};
                    }};

  const Endpoint endpoint = server.wait_endpoint();

  const json response = send_raw(
      endpoint, json{{"id", 5}, {"op", "ping"}, {"token", "wrong"}}.dump());

  CHECK(response["format_version"] == kFormatVersion);
  CHECK(response["id"] == 5);
  CHECK(response["status"] == false);
  CHECK(response["error"] == "unauthorized");
  CHECK(calls == 0);

  server.stop();
  server.rethrow_if_error();
}

TEST_CASE("IPC: malformed JSON returns an error envelope") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  TestServer server{endpoint_file, 0, [](const ipc::Request &) {
                      return ipc::Reply{{{"status", true}}, false};
                    }};

  const Endpoint endpoint = server.wait_endpoint();
  const json response = send_raw(endpoint, "this is not json");

  CHECK(response["format_version"] == kFormatVersion);
  CHECK(response["id"].is_null());
  CHECK(response["status"] == false);
  CHECK(response["error"].get<std::string>().starts_with("invalid json"));

  server.stop();
  server.rethrow_if_error();
}

TEST_CASE("IPC: a stop reply shuts down and removes the endpoint") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  TestServer server{endpoint_file, 0, [](const ipc::Request &request) {
                      const bool stop =
                          request.body.value("op", std::string{}) == "shutdown";

                      return ipc::Reply{{{"status", true}}, stop};
                    }};

  const Endpoint endpoint = server.wait_endpoint();
  const json response = send_request(endpoint, {{"id", 1}, {"op", "shutdown"}});

  CHECK(response["status"] == true);
  CHECK(server.wait_done(5s));
  CHECK_FALSE(fs::exists(endpoint_file));
  server.rethrow_if_error();
}

TEST_CASE("IPC: idle timeout shuts down and removes the endpoint") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  TestServer server{endpoint_file, 1, [](const ipc::Request &) {
                      return ipc::Reply{{{"status", true}}, false};
                    }};

  std::ignore = server.wait_endpoint();

  CHECK(server.wait_done(5s));
  CHECK_FALSE(fs::exists(endpoint_file));
  server.rethrow_if_error();
}

TEST_CASE("IPC: SIGTERM stops the server and removes the endpoint") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  TestServer server{endpoint_file, 0, [](const ipc::Request &) {
                      return ipc::Reply{{{"status", true}}, false};
                    }};

  std::ignore = server.wait_endpoint();

  CHECK(std::raise(SIGTERM) == 0);
  CHECK(server.wait_done(5s));
  CHECK_FALSE(fs::exists(endpoint_file));
  server.rethrow_if_error();
}

TEST_CASE("IPC: explicit stop shuts down a running server") {
  TempDir dir;
  const fs::path endpoint_file = dir.path() / "worker.json";

  TestServer server{endpoint_file, 0, [](const ipc::Request &) {
                      return ipc::Reply{{{"status", true}}, false};
                    }};

  std::ignore = server.wait_endpoint();
  server.stop();

  CHECK_FALSE(fs::exists(endpoint_file));
  server.rethrow_if_error();
}
