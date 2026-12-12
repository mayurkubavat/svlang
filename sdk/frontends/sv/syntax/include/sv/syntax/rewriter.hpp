// =============================================================================
// sv/syntax/rewriter.hpp — Lossless Trivia-Preserving Printer & SyntaxRewriter
// =============================================================================
//
// Design Patterns:
//   - Lossless Trivia-Preserving Token Stream (`LosslessSource`, `LexLossless`,
//     `PrintTokensLossless`, `PrintLossless`): preserves all whitespace,
//     newlines, line/block comments, attributes, compiler directives, and
//     trailing EOF trivia for byte-for-byte source round-tripping.
//   - Transform / Builder (`SyntaxRewriter`): records exact byte-range
//     `TextReplacement` edits derived from the `CompilationUnit` AST and
//     lossless token stream, validates disjoint bounds, macro-call preservation,
//     and parse cleanliness, and exposes `Edits()` for transactional commits.
// =============================================================================

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/token.hpp"

namespace sv::syntax {

/// Lossless SystemVerilog token stream together with trailing EOF trivia.
///
/// Guarantees byte-for-byte reconstruction via `PrintLossless`:
/// `PrintLossless(*LexLossless(text)) == text`.
struct LosslessSource {
  std::vector<Token> tokens;
  std::string trailing_trivia;
};

/// Reconstructs byte-for-byte source text from a token stream lexed with
/// `LexOptions{.capture_trivia = true}` plus optional trailing EOF trivia.
[[nodiscard]] std::string PrintTokensLossless(const std::vector<Token>& tokens,
                                              std::string_view trailing_trivia = {});

/// Lexes a `SourceManager` buffer with full lossless trivia capture (`capture_trivia = true`).
[[nodiscard]] Result<LosslessSource> LexLossless(const SourceManager& sm, uint32_t file_id);

/// Lexes an in-memory SystemVerilog source buffer with full lossless trivia capture.
[[nodiscard]] Result<LosslessSource> LexLossless(std::string_view text);

/// Reconstructs byte-for-byte identical original source text from a `LosslessSource`.
[[nodiscard]] std::string PrintLossless(const LosslessSource& src);

/// Single surgical byte-range text replacement produced by `SyntaxRewriter`.
struct TextReplacement {
  uint32_t byte_offset = 0;
  uint32_t byte_length = 0;
  std::string replacement;
  std::string reason;
};

/// Structural, trivia-preserving SystemVerilog source rewriter (Transform / Builder pattern).
///
/// Computes exact byte-span `TextReplacement` edits over an original source buffer and its
/// parsed `CompilationUnit` AST without disturbing surrounding comments, indentation, or
/// formatting. Produced edits can be applied standalone via `ApplyToString` or fed directly
/// into higher-layer transactional refactoring pipelines.
class SyntaxRewriter {
 public:
  /// Constructs a rewriter bound to a parsed `CompilationUnit` and its exact original source.
  SyntaxRewriter(const CompilationUnit& unit, std::string_view source);

  /// Renames all matching identifier tokens from `old_name` to `new_name` via exact byte spans.
  /// Never modifies comments, string literals, compiler directive lines, or macro names.
  Status RenameIdentifier(std::string_view old_name, std::string_view new_name);

  /// Inserts `port_decl` cleanly into the ANSI module header of `module_name`,
  /// preserving surrounding indentation, line endings, and comments.
  Status InsertModulePort(std::string_view module_name, std::string_view port_decl);

  /// Renames parameter/localparam `old_param` to `new_param` at its declaration and all
  /// unqualified references within `module_name`.
  Status RenameModuleParam(std::string_view module_name, std::string_view old_param,
                           std::string_view new_param);

  /// Queues a surgical AST-node replacement spanning `[span.start_offset, span.end_offset)`.
  Status ReplaceSpan(SourceSpan span, std::string replacement, std::string reason = {});

  /// Validates disjoint bounds, macro-call preservation, and parse cleanliness, then applies
  /// all queued edits to `original_source`.
  [[nodiscard]] Result<std::string> ApplyToString(std::string_view original_source) const;

  /// Returns all queued byte-range edits in insertion order.
  [[nodiscard]] const std::vector<TextReplacement>& Edits() const noexcept { return edits_; }

 private:
  [[nodiscard]] Status EnsureTokens() const;

  const CompilationUnit* unit_ = nullptr;
  std::string source_;
  mutable bool tokens_lexed_ = false;
  mutable std::vector<Token> tokens_;
  std::vector<TextReplacement> edits_;
};

}  // namespace sv::syntax
