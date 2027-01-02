/// @file
/// @brief NFS-Safe Disk-Backed Content-Addressed Compilation Unit Store (`UnitCasStore`).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/base/hash.hpp"
#include "sv/db/svdb.hpp"
#include "sv/db/unit_cas.hpp"
#include "svdb_internal.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace sv::db {

namespace {

constexpr std::string_view kUnitCasKeyDomain = "sv.cas.unit.v1";

[[nodiscard]] uint64_t CurrentProcessId() noexcept {
#ifdef _WIN32
  return static_cast<uint64_t>(::GetCurrentProcessId());
#else
  return static_cast<uint64_t>(::getpid());
#endif
}

[[nodiscard]] uint64_t SplitMix64(uint64_t x) noexcept {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30u)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27u)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31u);
}

[[nodiscard]] uint64_t ProcessEntropySeed() noexcept {
  static const uint64_t kSeed = []() noexcept -> uint64_t {
    uint64_t entropy = CurrentProcessId();
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    entropy ^= SplitMix64(static_cast<uint64_t>(now));
    std::random_device rd;
    const auto r0 = static_cast<uint64_t>(rd());
    const auto r1 = static_cast<uint64_t>(rd());
    entropy ^= SplitMix64((r0 << 32u) | r1);
    return entropy;
  }();
  return kSeed;
}

[[nodiscard]] std::string FormatHex64(uint64_t v) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out(16u, '0');
  for (size_t i = 0; i < 16u; ++i) {
    const auto shift = static_cast<uint32_t>((15u - i) * 4u);
    out[i] = kHex[(v >> shift) & 0x0fULL];
  }
  return out;
}

std::atomic<uint64_t> g_tmp_counter{0u};

}  // namespace

namespace detail {

Status AtomicWriteFile(const std::filesystem::path& dest_path, std::span<const uint8_t> bytes,
                       bool treat_valid_race_as_hit) {
  std::error_code ec;
  std::filesystem::create_directories(dest_path.parent_path(), ec);
  if (ec) {
    return std::unexpected(
        Error::Make(ErrorCode::kIo, sv::Format("failed to create CAS directory '{}': {}",
                                               dest_path.parent_path().string(), ec.message())));
  }

  const uint64_t seq = g_tmp_counter.fetch_add(1u, std::memory_order_relaxed);
  const uint64_t nonce = SplitMix64(ProcessEntropySeed() ^ seq);
  const std::filesystem::path tmp_path =
      dest_path.parent_path() / sv::Format("{}.tmp.{}.{}.{}", dest_path.filename().string(),
                                           CurrentProcessId(), FormatHex64(nonce), seq);

  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format("failed to open CAS temp file '{}'", tmp_path.string())));
    }
    if (!bytes.empty()) {
      ofs.write(reinterpret_cast<const char*>(bytes.data()),
                static_cast<std::streamsize>(bytes.size()));
    }
    ofs.flush();
    ofs.close();
    if (!ofs.good()) {
      std::error_code rm_ec;
      std::filesystem::remove(tmp_path, rm_ec);
      return std::unexpected(Error::Make(
          ErrorCode::kIo, sv::Format("I/O error writing CAS temp file '{}'", tmp_path.string())));
    }
  }

  std::filesystem::rename(tmp_path, dest_path, ec);
  if (ec) {
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    if (treat_valid_race_as_hit && MappedSvdbView::Open(dest_path).has_value()) {
      return OkStatus();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kIo,
        sv::Format("failed to publish CAS entry '{}': {}", dest_path.string(), ec.message())));
  }

  return OkStatus();
}

}  // namespace detail

Digest256 ComputeUnitCasKey(const UnitCasKeyInput& in) {
  Blake3Hasher h = Blake3Hasher::WithDomain(kUnitCasKeyDomain);

  h.UpdateLengthPrefixed(in.canonical_source_path);
  h.Update(in.source_content_digest.bytes);

  // Canonicalize include list order for determinism.
  std::vector<std::pair<std::string, Digest256>> sorted_includes = in.includes;
  std::ranges::sort(sorted_includes, [](const auto& a, const auto& b) {
    if (a.first != b.first) {
      return a.first < b.first;
    }
    return a.second < b.second;
  });
  const auto inc_dup = std::ranges::unique(sorted_includes);
  sorted_includes.erase(inc_dup.begin(), inc_dup.end());
  h.UpdateU64(static_cast<uint64_t>(sorted_includes.size()));
  for (const auto& [inc_path, inc_digest] : sorted_includes) {
    h.UpdateLengthPrefixed(inc_path);
    h.Update(inc_digest.bytes);
  }

  // Canonicalize defines with last-wins deduplication before sorting by key.
  std::map<std::string, std::string> dedup_defines;
  for (const auto& [name, val] : in.defines) {
    dedup_defines[name] = val;
  }
  h.UpdateU64(static_cast<uint64_t>(dedup_defines.size()));
  for (const auto& [name, val] : dedup_defines) {
    h.UpdateLengthPrefixed(name);
    h.UpdateLengthPrefixed(val);
  }

  // Preserve include search directory order (search priority affects header shadowing).
  h.UpdateU64(static_cast<uint64_t>(in.include_dirs.size()));
  for (const std::string& dir : in.include_dirs) {
    h.UpdateLengthPrefixed(dir);
  }

  // Language edition, policy, compatibility flags, CU mode, and ABI tag.
  h.UpdateU32(static_cast<uint32_t>(in.lrm_edition));
  h.UpdateU32(static_cast<uint32_t>(in.edition_policy.enabled_editions));
  h.UpdateU32(static_cast<uint32_t>(in.edition_policy.default_edition));
  h.UpdateU64(in.edition_policy.disabled_features);
  h.UpdateU8(in.vcs_compat_ops ? 1u : 0u);
  h.UpdateU8(static_cast<uint8_t>(in.cu_mode));
  h.UpdateLengthPrefixed(in.compiler_abi_tag);

  return h.Finalize256();
}

UnitCasStore::UnitCasStore(std::filesystem::path cas_root) : cas_root_(std::move(cas_root)) {}

std::filesystem::path UnitCasStore::EntryPath(const Digest256& key) const {
  const std::string hex = key.ToHex();
  return cas_root_ / "units" / hex.substr(0u, 2u) / (hex + ".svdb");
}

bool UnitCasStore::Contains(const Digest256& key) const noexcept {
  std::error_code ec;
  return std::filesystem::is_regular_file(EntryPath(key), ec) && !ec;
}

Status UnitCasStore::Put(const Digest256& key, const syntax::PreprocessOutput& pp,
                         const syntax::SourceManager& sm,
                         const syntax::ReducedInterfaceSummary& bmi,
                         std::span<const Diagnostic> diagnostics) const {
  const std::filesystem::path dest_path = EntryPath(key);
  // Short-circuit only if an existing entry is fully valid; corrupt entries are healed below.
  if (Contains(key) && MappedSvdbView::Open(dest_path).has_value()) {
    return OkStatus();
  }

  SV_ASSIGN_OR_RETURN(
      const std::vector<uint8_t> bytes,
      SerializePreprocessedUnitSvdb(pp, sm, bmi, diagnostics, key.Truncate128().lo));

  return detail::AtomicWriteFile(dest_path, bytes, /*treat_valid_race_as_hit=*/true);
}

Result<std::optional<MappedSvdbView>> UnitCasStore::GetMapped(const Digest256& key) const {
  const std::filesystem::path path = EntryPath(key);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::optional<MappedSvdbView>{std::nullopt};
  }
  auto view_res = MappedSvdbView::Open(path);
  if (!view_res.has_value()) {
    // Corrupt or truncated farm file degrades cleanly to cache miss.
    return std::optional<MappedSvdbView>{std::nullopt};
  }
  return std::optional<MappedSvdbView>{std::move(*view_res)};
}

Result<std::optional<syntax::ReducedInterfaceSummary>> UnitCasStore::ReadInterfaceSummary(
    const Digest256& key) const {
  const std::filesystem::path path = EntryPath(key);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::optional<syntax::ReducedInterfaceSummary>{std::nullopt};
  }
  auto view_res = MappedSvdbView::OpenHeaderOnly(path);
  if (!view_res.has_value()) {
    return std::optional<syntax::ReducedInterfaceSummary>{std::nullopt};
  }
  auto bmi_res = view_res->ReadInterfaceSummary();
  if (!bmi_res.has_value()) {
    return std::optional<syntax::ReducedInterfaceSummary>{std::nullopt};
  }
  return std::optional<syntax::ReducedInterfaceSummary>{std::move(*bmi_res)};
}

}  // namespace sv::db
