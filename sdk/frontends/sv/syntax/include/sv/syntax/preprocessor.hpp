/// @file
/// @brief IEEE 1800-2023 §22 SystemVerilog Preprocessor.
///
/// The preprocessor sits between `SourceManager` and `Parser`, expanding
/// line-level directives (`define`, `include`, `ifdef`, `timescale`) into a
/// flat `std::vector<Token>` where every expanded token carries both its
/// definition site (`file`, `line`) and its invocation site
/// (`expansion_file`, `expansion_line`) inside `SourceLoc`.
///
/// Supported IEEE 1800-2023 §22 directives:
///   - `include "file"` / `include <file>` (with cycle and depth guard)
///   - `define NAME body` and function-like `define NAME(a, b=1) body`
///   - `undef NAME`, `undefineall`
///   - `ifdef` / `ifndef` / `elsif` / `else` / `endif`
///   - `timescale <unit> / <precision>` (captured into `PreprocessOutput::timescale`)
///   - `default_nettype`, `resetall`, `celldefine`, `endcelldefine`, `line`

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
#include "sv/syntax/edition.hpp"
#include "sv/syntax/protect.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/token.hpp"

namespace sv::syntax {

namespace pp_detail {
class TokenChunkBuffer;
}  // namespace pp_detail

/// Parsed `` `timescale <unit> / <precision> `` in base-10 log seconds
/// (e.g. `1ns` -> `-9`, `100ps` -> `-10`, `1ps` -> `-12`).
struct Timescale {
  int32_t unit_exp = -9;       ///< Default `1ns`.
  int32_t precision_exp = -9;  ///< Default `1ns`.

  /// Equality comparison operator.
  constexpr bool operator==(const Timescale&) const noexcept = default;
};

/// Single preprocessor macro definition.
struct MacroDef {
  /// Identifier name.
  std::string name;
  /// Function like.
  bool function_like = false;
  /// Parameter list or map.
  std::vector<std::string> params;
  /// Defaults.
  std::vector<std::optional<std::string>> defaults;
  /// Contained statement or item body.
  std::string body;
  /// Def loc.
  SourceLoc def_loc = SourceLoc::Unknown();
};

/// Recorded preprocessor macro invocation site (populated when `record_metadata` is true).
struct MacroRef {
  /// Identifier name.
  std::string name;
  /// Call loc.
  SourceLoc call_loc = SourceLoc::Unknown();
  /// Call end loc.
  SourceLoc call_end_loc = SourceLoc::Unknown();
  /// Def loc.
  SourceLoc def_loc = SourceLoc::Unknown();
  /// Argument list.
  std::vector<std::string> args;
};

/// Source range skipped by an inactive `` `ifdef `` / `` `ifndef `` / `` `elsif `` / `` `else ``
/// conditional branch (populated when `record_metadata` is true).
struct InactiveRange {
  /// 1-based `SourceManager` file identifier.
  uint32_t file_id = 0;
  /// Start line.
  uint32_t start_line = 0;
  /// End line.
  uint32_t end_line = 0;
  /// Start offset.
  uint32_t start_offset = 0;
  /// End offset.
  uint32_t end_offset = 0;
};

/// Configuration passed into `Preprocessor` (CLI `-D` / `+define+` macros).
struct PreprocessOptions {
  /// Initial defines.
  std::unordered_map<std::string, std::string> initial_defines;
  /// Max include depth.
  uint32_t max_include_depth = 64;
  /// Max macro depth.
  uint32_t max_macro_depth = 512;
  uint64_t max_macro_expansions = 2'000'000;                              ///< `0` = unlimited.
  size_t max_expanded_bytes = size_t{256} * size_t{1024} * size_t{1024};  ///< `0` = unlimited.
  bool vcs_compat_ops = false;   ///< Accept legacy wildcard equality `=?=` / `!?=` operators.
  bool record_metadata = false;  ///< Capture `macro_defs`, `macro_refs`, and `inactive_ranges`.
  EditionPolicy edition_policy = EditionPolicy::All();  ///< Active IEEE edition policy.
  std::shared_ptr<const sv::VfsSnapshot> vfs;  ///< Optional immutable VFS overlay for includes.
  std::shared_ptr<const ProtectKeyStore>
      protect_key_store;                 ///< Optional IEEE 1735-2014 in-memory key store.
  DiagnosticBag* diagnostics = nullptr;  ///< Optional multi-diagnostic collector.
};

/// Recorded IEEE 1800-2023 §22.12 `` `line `` directive.
struct LineDirectiveRecord {
  /// Token index.
  size_t token_index = 0;
  /// 1-based source line number.
  uint32_t line = 1;
  /// Source file path or identifier.
  std::string file;
  /// Level.
  uint8_t level = 0;
};

/// Output of preprocessing one or more source files.
struct PreprocessOutput {
  /// Tokens.
  std::vector<Token> tokens;
  /// Timescale.
  Timescale timescale{};
  /// Default nettype.
  std::string default_nettype = "wire";
  /// Macro defs.
  std::vector<MacroDef> macro_defs;
  /// Macro refs.
  std::vector<MacroRef> macro_refs;
  /// Inactive ranges.
  std::vector<InactiveRange> inactive_ranges;
  /// IEEE 1800-2023 §22.10 `` `celldefine `` / `` `endcelldefine `` / `` `resetall ``
  /// transitions indexed by output token position (`{tok_idx, in_celldefine}`).
  std::vector<std::pair<size_t, bool>> celldefines;
  /// IEEE 1800-2023 §22.7 `` `timescale `` / `` `resetall `` transitions indexed by
  /// output token position (`std::nullopt` when unset or cleared by `` `resetall ``).
  std::vector<std::pair<size_t, std::optional<Timescale>>> timescales;
  /// IEEE 1800-2023 §22.12 `` `line `` directives encountered in order.
  std::vector<LineDirectiveRecord> line_directives;
  /// IEEE 1735-2014 protected envelopes encountered during preprocessing.
  std::vector<ProtectedRegionInfo> protected_regions;
};

/// IEEE 1800-2023 §22 preprocessor transforming source buffers into a flat token stream.
class Preprocessor {
 public:
  /// Constructs a `Preprocessor` instance.
  Preprocessor(SourceManager& sources, PreprocessOptions options = {});

  /// Preprocesses `file_ids` in compilation-unit order, sharing macro state across files.
  [[nodiscard]] Result<PreprocessOutput> PreprocessFiles(const std::vector<uint32_t>& file_ids);

  /// Defines an object-like macro programmatically (e.g., from CLI `-DNAME=VAL`).
  void Define(std::string name, std::string body = {});

  /// Returns true if macro `name` is currently defined.
  [[nodiscard]] bool IsDefined(std::string_view name) const noexcept;

 private:
  struct CompiledMacro {
    MacroDef def;
    bool self_referencing = false;
    bool has_backtick = false;
  };

  struct TransparentStringHash {
    using is_transparent = void;
    [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
    [[nodiscard]] size_t operator()(const std::string& s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
  };

  struct CondFrame {
    bool parent_active = true;
    bool any_branch_taken = false;
    bool current_active = true;
    bool seen_else = false;
    SourceLoc loc = SourceLoc::Unknown();
  };

  [[nodiscard]] bool IsActive() const noexcept {
    return cond_stack_.empty() || cond_stack_.back().current_active;
  }

  Status EmitOrFail(DiagnosticCode code, std::string message, SourceLoc loc, uint32_t span_len = 1,
                    std::vector<std::string> suggestions = {}) const;
  Status ProcessFile(uint32_t file_id, uint32_t include_depth, pp_detail::TokenChunkBuffer& out);
  Status ExpandText(std::string_view text, uint32_t file_id, uint32_t base_offset,
                    uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                    uint32_t exp_line, SourceLoc macro_def_loc, pp_detail::TokenChunkBuffer& out);
  Status HandleDirective(std::string_view text, size_t& pos, uint32_t file_id, uint32_t base_offset,
                         uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                         uint32_t exp_line, SourceLoc macro_def_loc,
                         pp_detail::TokenChunkBuffer& out);
  Status ParseDefine(std::string_view text, size_t& pos, SourceLoc loc);
  Status ParseTimescale(std::string_view text, size_t& pos, SourceLoc loc, size_t tok_idx);
  Status HandlePragmaProtect(std::string_view rest, std::string_view text, size_t& pos,
                             SourceLoc loc, uint32_t include_depth, uint32_t macro_depth,
                             pp_detail::TokenChunkBuffer& out);
  Result<std::string> SubstituteMacro(const CompiledMacro& compiled,
                                      const std::vector<std::string>& args, SourceLoc call_loc,
                                      uint32_t initial_depth = 0,
                                      DiagnosticCode* out_err_code = nullptr);
  void ResetMetadata() noexcept;
  void RecordMacroDef(const MacroDef& def);
  void RecordMacroRef(std::string_view name, SourceLoc call_loc, SourceLoc call_end_loc,
                      SourceLoc def_loc, const std::vector<std::string>& args);
  void OnCondStateTransition(bool was_active, bool now_active, uint32_t file_id,
                             uint32_t base_offset, std::string_view text, size_t directive_pos,
                             size_t after_pos);
  void ClosePendingInactiveRange(uint32_t file_id, size_t file_end_offset);
  void FinalizeMetadata(PreprocessOutput& out);

  struct PendingInactiveSpan {
    bool active = false;
    uint32_t file_id = 0;
    uint32_t start_line = 0;
    uint32_t start_offset = 0;
  };

  SourceManager& sources_;
  PreprocessOptions options_;
  std::unordered_map<std::string, std::shared_ptr<const CompiledMacro>, TransparentStringHash,
                     std::equal_to<>>
      macros_;
  std::vector<CondFrame> cond_stack_;
  Timescale timescale_{};
  std::optional<Timescale> active_timescale_;
  std::string default_nettype_ = "wire";
  bool in_celldefine_ = false;
  std::vector<std::pair<size_t, bool>> recorded_celldefines_;
  std::vector<std::pair<size_t, std::optional<Timescale>>> recorded_timescales_;
  std::vector<LineDirectiveRecord> recorded_line_directives_;
  struct LineOverrideState {
    uint32_t directive_phys_line = 0;
    uint32_t target_line = 1;
    std::string logical_file;
  };
  std::vector<std::optional<LineOverrideState>> file_line_overrides_;
  uint32_t current_expansion_id_ = 0;
  std::vector<std::string> active_macros_;
  std::vector<LrmEdition> keyword_edition_stack_;  ///< IEEE §22.14 `begin_keywords` stack.
  uint64_t macro_expansion_count_ = 0;
  size_t invocation_expanded_bytes_ = 0;
  bool macro_limit_reported_ = false;
  PendingInactiveSpan pending_inactive_{};
  struct ActiveProtectEnvelope {
    uint32_t file_id = 0;
    uint32_t envelope_line = 0;
    bool has_encrypted_envelope = false;
    std::string key_owner;
    std::string key_name;
    std::string key_method;
    std::string data_method;
    ProtectEncoding encoding = ProtectEncoding::kBase64;
    ProtectRights rights;
    std::vector<uint8_t> encrypted_key_block;
  };
  std::optional<ActiveProtectEnvelope> protect_state_;
  std::vector<ProtectedRegionInfo> recorded_protected_regions_;
  std::vector<MacroDef> recorded_macro_defs_;
  std::vector<MacroRef> recorded_macro_refs_;
  std::vector<InactiveRange> recorded_inactive_ranges_;
};

}  // namespace sv::syntax
