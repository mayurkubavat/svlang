/// @file
/// @brief Internal preprocessor state and chunked token buffer shared across `preprocessor*.cpp`.
///
/// Invariant: internal to `sv::syntax`; never installed as a public header.

// =============================================================================
// sv/syntax/src/preprocessor_internal.hpp — Internal Preprocessor & Lexer Helpers
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax::pp_detail {

inline bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

inline bool IsIdentStart(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

inline bool IsIdentCont(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '$';
}

inline void SkipSpacesNoNewline(std::string_view s, size_t& pos) noexcept {
  while (pos < s.size() && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\r')) {
    ++pos;
  }
}

inline std::string_view Trim(std::string_view sv) noexcept {
  while (!sv.empty() && IsAsciiSpace(sv.front())) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && IsAsciiSpace(sv.back())) {
    sv.remove_suffix(1);
  }
  return sv;
}

/// Segmented chunked token buffer (Chunked Arena pattern) used during preprocessing.
///
/// Avoids geometric doubling reallocations of a single huge `std::vector<Token>` (which
/// would otherwise double peak RSS during large compilation units). On completion,
/// `MaterializeInto()` reserves the exact final token count once and moves tokens
/// chunk-by-chunk while immediately releasing each drained chunk.
class TokenChunkBuffer {
 public:
  // 12 tokens * 80 B = 960 B (<= 1008 B tiny-allocator quantum), so drained chunks
  // return directly to the small-object free list and are immediately recycled by
  // downstream AST node allocations during parsing rather than trapped in large-VM cache.
  static constexpr size_t kChunkCapacity = 12;

  explicit TokenChunkBuffer(size_t chunk_capacity = kChunkCapacity) noexcept
      : chunk_capacity_(chunk_capacity > 0 ? chunk_capacity : 16) {}

  void push_back(Token&& tok) {
    if (chunks_.empty() || chunks_.back().size() == chunk_capacity_) {
      chunks_.emplace_back();
      chunks_.back().reserve(chunk_capacity_);
    }
    chunks_.back().push_back(std::move(tok));
    ++total_;
  }

  [[nodiscard]] Token& back() noexcept { return chunks_.back().back(); }
  [[nodiscard]] size_t size() const noexcept { return total_; }
  [[nodiscard]] bool empty() const noexcept { return total_ == 0; }

  /// Moves all buffered tokens into `out` with one exact reservation and frees each chunk
  /// immediately after draining it to keep physical footprint flat.
  void MaterializeInto(std::vector<Token>& out) {
    out.reserve(out.size() + total_);
    for (auto& chunk : chunks_) {
      for (Token& tok : chunk) {
        out.push_back(std::move(tok));
      }
      std::vector<Token>{}.swap(chunk);
    }
    chunks_.clear();
    total_ = 0;
  }

 private:
  std::vector<std::vector<Token>> chunks_;
  size_t total_ = 0;
  size_t chunk_capacity_ = kChunkCapacity;
};

/// Directly lexes `text` into `out` without allocating an intermediate token vector or emitting
/// a trailing `kEof`. Computes exact per-token `SourceLoc` and `byte_offset` in a single pass.
Status LexSnippetInto(std::string_view text, SourceLoc origin, uint32_t base_byte_offset,
                      LrmEdition keyword_edition, DiagnosticBag* diags,
                      const SourceManager* sources, uint32_t expansion_id, LexOptions options,
                      TokenChunkBuffer& out);

/// Overload appending directly into a `std::vector<Token>` (used for small directive lookaheads).
Status LexSnippetInto(std::string_view text, SourceLoc origin, uint32_t base_byte_offset,
                      LrmEdition keyword_edition, DiagnosticBag* diags,
                      const SourceManager* sources, uint32_t expansion_id, LexOptions options,
                      std::vector<Token>& out);

std::string ReadLogicalLine(std::string_view s, size_t& pos);
Result<int32_t> ParseTimeUnitSpec(std::string_view spec, SourceLoc loc);

}  // namespace sv::syntax::pp_detail
