#include "core/merkle.hpp"

#include <openssl/evp.h>

#include <algorithm>

namespace qdcg::core {

namespace {

std::vector<const FileRecord *>
sorted_by_path(std::span<const FileRecord> files) {
  std::vector<const FileRecord *> sorted;
  sorted.reserve(files.size());

  for (const auto &f : files) {
    sorted.push_back(&f);
  }

  std::sort(sorted.begin(), sorted.end(),
            [](const FileRecord *a, const FileRecord *b) {
              return a->path < b->path;
            });

  return sorted;
}

void feed_file(EVP_MD_CTX *ctx, const FileRecord &f) {
  const auto write_u64 = [&](std::uint64_t v) {
    unsigned char buf[8];

    for (int i = 0; i < 8; ++i) {
      buf[i] = (v >> (i * 8)) & 0xFF;
    }

    EVP_DigestUpdate(ctx, buf, 8);
  };

  write_u64(f.path.size());
  EVP_DigestUpdate(ctx, f.path.data(), f.path.size());
  write_u64(f.sha256.size());
  EVP_DigestUpdate(ctx, f.sha256.data(), f.sha256.size());
}

std::string to_hex(const unsigned char *data, unsigned len) {
  static constexpr char hex[] = "0123456789abcdef";

  std::string out;
  out.reserve(len * 2);

  for (unsigned i = 0; i < len; ++i) {
    out.push_back(hex[data[i] >> 4]);
    out.push_back(hex[data[i] & 0xF]);
  }

  return out;
}

} // namespace

std::string merkle_root(std::span<const FileRecord> files) {
  auto sorted = sorted_by_path(files);

  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);

  for (const FileRecord *f : sorted) {
    feed_file(ctx, *f);
  }

  unsigned char hash[EVP_MAX_MD_SIZE];
  unsigned int len = 0;
  EVP_DigestFinal_ex(ctx, hash, &len);
  EVP_MD_CTX_free(ctx);

  return to_hex(hash, len);
}

std::vector<FileChange> diff_files(std::span<const FileRecord> old_files,
                                   std::span<const FileRecord> new_files) {
  auto old_sorted = sorted_by_path(old_files);
  auto new_sorted = sorted_by_path(new_files);

  std::vector<FileChange> changes;
  std::size_t i = 0, j = 0;

  while (i < old_sorted.size() && j < new_sorted.size()) {
    if (old_sorted[i]->path == new_sorted[j]->path) {
      if (old_sorted[i]->sha256 != new_sorted[j]->sha256) {
        changes.push_back({new_sorted[j]->path, FileChange::Kind::Modified});
      }

      ++i, ++j;
    }

    else if (old_sorted[i]->path < new_sorted[j]->path) {
      changes.push_back({old_sorted[i]->path, FileChange::Kind::Removed});
      ++i;
    }

    else {
      changes.push_back({new_sorted[j]->path, FileChange::Kind::Added});
      ++j;
    }
  }

  for (; i < old_sorted.size(); ++i) {
    changes.push_back({old_sorted[i]->path, FileChange::Kind::Removed});
  }

  for (; j < new_sorted.size(); ++j) {
    changes.push_back({new_sorted[j]->path, FileChange::Kind::Added});
  }

  return changes;
}

} // namespace qdcg::core
