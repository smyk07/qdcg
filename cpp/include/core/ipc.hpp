#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>

namespace qdcg::core::ipc {

struct Request {
  nlohmann::json body;
  std::uint64_t sequence = 0;
};

struct Reply {
  nlohmann::json body;
  bool stop = false;
};

class IPC {

private:
  std::filesystem::path endpoint_file;
  int idle_timeout_seconds = 60 * 5;

  std::atomic_bool stop_{false};

public:
  using Handler = std::function<Reply(const Request &)>;

  explicit IPC(const std::filesystem::path endpoint_file,
               int idle_timeout_seconds);

  ~IPC();

  IPC(const IPC &) = delete;
  IPC &operator=(const IPC &) = delete;

  void serve(const Handler &handler);
  void stop();
};

} // namespace qdcg::core::ipc
