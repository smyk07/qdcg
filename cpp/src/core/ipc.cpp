#include "core/ipc.hpp"
#include "core/graph.hpp"

#include <asio.hpp>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <print>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace qdcg::core::ipc {

namespace {

using asio::ip::tcp;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

using SignalHandler = void (*)(int);

std::atomic<IPC *> g_active_ipc{nullptr};
SignalHandler g_previous_sigint = SIG_DFL;

#ifdef SIGTERM
SignalHandler g_previous_sigterm = SIG_DFL;
#endif

void handle_signal(int) {
  if (IPC *ipc = g_active_ipc.load(std::memory_order_relaxed))
    ipc->stop();
}

long process_id() {
#ifdef _WIN32
  return static_cast<long>(_getpid());
#else
  return static_cast<long>(getpid());
#endif
}

std::string random_token() {
  std::random_device rd;
  std::mt19937_64 gen(rd());
  std::uniform_int_distribution<std::uint64_t> dist;

  std::ostringstream out;
  out << std::hex << dist(gen) << dist(gen);
  return out.str();
}

void write_endpoint_file(const std::filesystem::path &path,
                         const std::string &token, std::uint16_t port) {
  std::error_code ec;

  if (!path.parent_path().empty())
    std::filesystem::create_directories(path.parent_path(), ec);

  json endpoint{
      {"format_version", kFormatVersion},
      {"pid", process_id()},
      {"host", "127.0.0.1"},
      {"port", port},
      {"token", token},
  };

  auto temporary = path;
  temporary += ".tmp";

  {
    std::ofstream out{temporary, std::ios::binary | std::ios::trunc};
    if (!out)
      throw std::runtime_error("could not open endpoint file for writing");

#ifndef _WIN32
    std::filesystem::permissions(temporary,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace, ec);
#endif

    out << endpoint.dump(2) << '\n';
  }

  std::filesystem::remove(path, ec);
  std::filesystem::rename(temporary, path, ec);

  if (ec)
    throw std::runtime_error("could not publish endpoint file: " +
                             ec.message());
}

class EndpointFileGuard {
public:
  explicit EndpointFileGuard(std::filesystem::path path)
      : path_(std::move(path)) {}

  EndpointFileGuard(const EndpointFileGuard &) = delete;
  EndpointFileGuard &operator=(const EndpointFileGuard &) = delete;

  ~EndpointFileGuard() {
    try {
      std::ifstream in{path_};

      if (in) {
        json endpoint;
        in >> endpoint;

        if (endpoint.value("pid", 0L) != process_id())
          return;
      }
    } catch (const std::exception &) {
    }

    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }

private:
  std::filesystem::path path_;
};

std::string trim_line(std::string line) {
  while (!line.empty() &&
         (line.back() == '\n' || line.back() == '\r' || line.back() == ' '))
    line.pop_back();
  return line;
}

void add_envelope(json &body, const json &request) {
  body["format_version"] = kFormatVersion;
  body["id"] = request.contains("id") ? request["id"] : json(nullptr);
}

json error_body(const json &request, std::string message) {
  json body{
      {"status", false},
      {"error", std::move(message)},
  };

  add_envelope(body, request);
  return body;
}

void send_json(tcp::socket &socket, const json &response) {
  std::string payload = response.dump();
  payload.push_back('\n');

  asio::error_code ec;
  asio::write(socket, asio::buffer(payload), ec);

  if (ec)
    std::println(stderr, "ipc: write failed: {}", ec.message());
}

bool handle_client(tcp::socket &socket, const std::string &token,
                   std::uint64_t &requests, const IPC::Handler &handler) {
  std::string request_line;
  asio::error_code ec;

  asio::read_until(socket, asio::dynamic_buffer(request_line), '\n', ec);

  if (ec && ec != asio::error::eof) {
    std::println(stderr, "ipc: read failed: {}", ec.message());
    return false;
  }

  request_line = trim_line(std::move(request_line));

  if (request_line.empty())
    return false;

  json request;

  try {
    request = json::parse(request_line);
  } catch (const std::exception &e) {
    send_json(socket, error_body(json::object(),
                                 std::string{"invalid json: "} + e.what()));
    return false;
  }

  if (request.value("token", std::string{}) != token) {
    send_json(socket, error_body(request, "unauthorized"));
    return false;
  }

  Request incoming{std::move(request), ++requests};
  Reply reply;

  try {
    reply = handler(incoming);
  } catch (const std::exception &e) {
    send_json(socket, error_body(incoming.body,
                                 std::string{"handler failed: "} + e.what()));
    return false;
  }

  if (!reply.body.is_object())
    reply.body =
        json{{"status", false}, {"error", "handler returned non-object"}};

  add_envelope(reply.body, incoming.body);
  send_json(socket, reply.body);

  return reply.stop;
}

} // namespace

IPC::IPC(const std::filesystem::path endpoint_file, int idle_timeout_seconds)
    : endpoint_file(endpoint_file), idle_timeout_seconds(idle_timeout_seconds) {

  if (endpoint_file.empty())
    throw std::invalid_argument("endpoint file path is required");

  if (idle_timeout_seconds < 0)
    throw std::invalid_argument("idle timeout must be >= 0");

  g_previous_sigint = std::signal(SIGINT, handle_signal);

#ifdef SIGTERM
  g_previous_sigterm = std::signal(SIGTERM, handle_signal);
#endif

  g_active_ipc.store(this, std::memory_order_release);
}

IPC::~IPC() {
  IPC *expected = this;

  if (!g_active_ipc.compare_exchange_strong(expected, nullptr))
    return;

  std::signal(SIGINT, g_previous_sigint);

#ifdef SIGTERM
  std::signal(SIGTERM, g_previous_sigterm);
#endif
}

void IPC::stop() { stop_.store(true); }

void IPC::serve(const Handler &handler) {
  asio::io_context io;

  tcp::endpoint endpoint{asio::ip::make_address("127.0.0.1"), 0};
  tcp::acceptor acceptor{io};

  acceptor.open(endpoint.protocol());
  acceptor.set_option(tcp::acceptor::reuse_address(true));
  acceptor.bind(endpoint);
  acceptor.listen(asio::socket_base::max_listen_connections);
  acceptor.non_blocking(true);

  const auto bound = acceptor.local_endpoint();
  const std::string token = random_token();

  write_endpoint_file(endpoint_file, token, bound.port());
  EndpointFileGuard endpoint_guard{endpoint_file};

  std::println(stderr, "ipc: listening on 127.0.0.1:{} pid={} endpoint={}",
               bound.port(), process_id(), endpoint_file.generic_string());

  std::uint64_t requests = 0;
  auto last_activity = Clock::now();
  const auto idle_timeout = std::chrono::seconds{idle_timeout_seconds};

  while (!stop_.load()) {
    tcp::socket socket{io};
    asio::error_code ec;

    std::ignore = acceptor.accept(socket, ec);

    if (!ec) {
      std::ignore = socket.set_option(tcp::no_delay(true), ec);

      last_activity = Clock::now();
      const bool should_stop = handle_client(socket, token, requests, handler);

      std::error_code close_ec;
      std::ignore = socket.shutdown(tcp::socket::shutdown_both, close_ec);
      std::ignore = socket.close(close_ec);

      last_activity = Clock::now();

      if (should_stop)
        break;

      continue;
    }

    if (ec == asio::error::would_block || ec == asio::error::try_again) {
      if (idle_timeout_seconds > 0 &&
          Clock::now() - last_activity >= idle_timeout) {
        std::println(stderr, "ipc: idle timeout, exiting");
        break;
      }

      std::this_thread::sleep_for(std::chrono::milliseconds{50});
      continue;
    }

    if (ec == asio::error::operation_aborted)
      break;

    throw std::runtime_error("accept failed: " + ec.message());
  }
}

} // namespace qdcg::core::ipc
