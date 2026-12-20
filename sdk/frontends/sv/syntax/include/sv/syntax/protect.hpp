/// @file
/// @brief IEEE 1735-2014 In-Memory IP Protection & Redaction
///
///
/// Implements in-memory IEEE 1735-2014 `` `pragma protect `` envelope parsing,
/// rights evaluation (`viewport`, `debug`, `error_handling`, `decrypt_license`),
/// symmetric decryption (`aes128-cbc` and `xor-cbc` over `base64`/`raw`), and
/// zero-leak diagnostic redaction. Decrypted plaintext is never persisted to
/// `SourceManager` or disk and temporary plaintext buffers are wiped before release.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"

namespace sv::syntax {

/// Payload encoding for IEEE 1735-2014 `key_block` / `data_block`.
enum class ProtectEncoding : uint8_t {
  kBase64 = 0,
  kRaw = 1,
};

/// IEEE 1735-2014 `error_handling` policy controlling diagnostic disclosure.
enum class ProtectErrorHandling : uint8_t {
  kSilent = 0,
  kRedacted = 1,
  kDelegated = 2,
  kPlain = 3,
};

/// Evaluated IEEE 1735-2014 rights block attached to a protected envelope.
struct ProtectRights {
  /// Error handling.
  ProtectErrorHandling error_handling = ProtectErrorHandling::kRedacted;
  /// Debug allowed.
  bool debug_allowed = false;
  /// Viewports.
  std::vector<std::pair<std::string, std::string>> viewports;
  /// Decrypt license.
  std::string decrypt_license;

  /// Returns true only when rights explicitly permit unredacted source diagnostics.
  [[nodiscard]] constexpr bool DiscloseSource() const noexcept {
    return debug_allowed && error_handling == ProtectErrorHandling::kPlain;
  }

  /// Returns true if a viewport explicitly grants `access` (or `"all"`) to `object`.
  [[nodiscard]] bool HasViewport(std::string_view object, std::string_view access) const noexcept;
};

/// Key-resolution request passed to `ProtectKeyStore::resolve_key`.
struct ProtectKeyRequest {
  /// Key owner.
  std::string key_owner;
  /// Key name.
  std::string key_name;
  /// Key method.
  std::string key_method;
  /// Data method.
  std::string data_method;
  /// Encrypted key block.
  std::vector<uint8_t> encrypted_key_block;
};

/// Callback bundle supplying session keys and license authorization strictly in memory.
struct ProtectKeyStore {
  /// Resolve key.
  std::function<std::optional<std::vector<uint8_t>>(const ProtectKeyRequest&)> resolve_key;
  /// Check license.
  std::function<bool(std::string_view license_name)> check_license;
};

/// Recorded metadata for one IEEE 1735-2014 protected envelope encountered during preprocessing.
struct ProtectedRegionInfo {
  /// 1-based `SourceManager` file identifier.
  uint32_t file_id = 0;
  /// Envelope line.
  uint32_t envelope_line = 0;
  /// Envelope end line.
  uint32_t envelope_end_line = 0;
  /// Token start.
  size_t token_start = 0;
  /// Token end.
  size_t token_end = 0;
  /// Key owner.
  std::string key_owner;
  /// Key name.
  std::string key_name;
  /// Key method.
  std::string key_method;
  /// Data method.
  std::string data_method;
  /// Encoding.
  ProtectEncoding encoding = ProtectEncoding::kBase64;
  /// Rights.
  ProtectRights rights;
  /// Decrypted.
  bool decrypted = false;

  /// Contains token.
  [[nodiscard]] constexpr bool ContainsToken(size_t token_idx) const noexcept {
    return token_start < token_end && token_idx >= token_start && token_idx < token_end;
  }

  /// Contains line.
  [[nodiscard]] constexpr bool ContainsLine(uint32_t fid, uint32_t line) const noexcept {
    return file_id == fid && line >= envelope_line &&
           line <= (envelope_end_line >= envelope_line ? envelope_end_line : envelope_line);
  }
};

/// Zero-leak redacted message substituted when `ProtectRights::DiscloseSource()` is false.
inline constexpr std::string_view kRedactedProtectedDiag =
    "error in IEEE 1735 protected IP region (details redacted by envelope rights)";

/// Returns `kRedactedProtectedDiag` when `rights.DiscloseSource()` is false; otherwise `original`.
[[nodiscard]] std::string RedactProtectedMessage(const ProtectRights& rights,
                                                 std::string_view original);

/// Overwrites `buf` bytes with zeroes before clearing it.
void WipeBuffer(std::vector<uint8_t>& buf) noexcept;
/// Wipe string.
void WipeString(std::string& str) noexcept;

/// Encodes / decodes RFC 4648 Base64 payloads (ignoring ASCII whitespace on decode).
[[nodiscard]] std::string Base64Encode(const std::vector<uint8_t>& data);
/// Base64 decode.
[[nodiscard]] Result<std::vector<uint8_t>> Base64Decode(std::string_view encoded);

/// Encrypts / decrypts IV-prefixed payloads using `"aes128-cbc"` or `"xor-cbc"`.
[[nodiscard]] Result<std::vector<uint8_t>> EncryptProtectPayload(std::string_view data_method,
                                                                 const std::vector<uint8_t>& key,
                                                                 const std::array<uint8_t, 16>& iv,
                                                                 std::string_view plaintext);
/// Decrypt protect payload.
[[nodiscard]] Result<std::vector<uint8_t>> DecryptProtectPayload(
    std::string_view data_method, const std::vector<uint8_t>& key,
    const std::vector<uint8_t>& ciphertext);

/// Formats a complete IEEE 1735-2014 `` `pragma protect `` envelope encrypting `sv_plaintext`.
[[nodiscard]] Result<std::string> EncryptProtectEnvelope(
    std::string_view key_owner, std::string_view key_name, std::string_view data_method,
    ProtectEncoding encoding, const std::vector<uint8_t>& key, const std::array<uint8_t, 16>& iv,
    const ProtectRights& rights, std::string_view sv_plaintext);

/// Redacts all diagnostics in `diags` originating inside protected envelopes whose rights forbid
/// disclosure (clearing notes, suggestions, labels, and column offsets to prevent any leakage).
void RedactProtectedDiagnostics(DiagnosticBag& diags,
                                const std::vector<ProtectedRegionInfo>& regions);

/// Redacts a single `sv::Error` if its location falls inside a non-disclosing protected envelope.
[[nodiscard]] Error RedactProtectedError(const Error& err,
                                         const std::vector<ProtectedRegionInfo>& regions);

/// Returns a `SourceLookup` wrapper that suppresses source line snippets inside non-disclosing
/// protected envelopes while passing through normal source lines unchanged.
[[nodiscard]] SourceLookup MakeProtectedSourceLookup(
    SourceLookup inner, const std::vector<ProtectedRegionInfo>& regions);

}  // namespace sv::syntax
