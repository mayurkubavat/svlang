/// @file
/// @brief IEEE 1800-2023 SystemVerilog Token Kinds & Representation
///
///
/// HOW THIS MODULE WORKS
/// ---------------------
/// A `Token` is a lightweight value type carrying:
///   - `TokenKind kind`      (compact `uint16_t` tag covering all IEEE 1800-2023
///                           keywords, operators, literals, and directives)
///   - `std::string text`    (canonical token text; owned so preprocessor macro
///                           expansions and token-pasting stay memory-safe)
///   - `SourceLoc loc`       (file, 1-based line/col, and macro expansion origin)
///   - `bool at_line_start`  (true if preceded only by whitespace/comments on its line)

#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"

namespace sv::syntax {

/// 8-byte lazy-allocated string wrapper (Flyweight Empty-State / Rare-Data Pointer pattern).
/// Occupies only 8 bytes with zero heap allocation when empty; preserves `std::string`-like
/// accessors and implicit conversion to `std::string_view`.
class CompactString {
 public:
  CompactString() noexcept = default;
  /// Constructs a `CompactString` instance.
  explicit CompactString(std::string s) {
    if (!s.empty()) {
      ptr_ = std::make_unique<std::string>(std::move(s));
    }
  }
  /// Constructs a `CompactString` instance.
  explicit CompactString(std::string_view sv) {
    if (!sv.empty()) {
      ptr_ = std::make_unique<std::string>(sv);
    }
  }
  /// Constructs a `CompactString` instance.
  explicit CompactString(const char* s) {
    if (s != nullptr && s[0] != '\0') {
      ptr_ = std::make_unique<std::string>(s);
    }
  }
  /// Constructs a `CompactString` instance.
  CompactString(const CompactString& other) {
    if (other.ptr_ != nullptr && !other.ptr_->empty()) {
      ptr_ = std::make_unique<std::string>(*other.ptr_);
    }
  }
  /// Default constructor for `CompactString`.
  CompactString(CompactString&&) noexcept = default;

  /// Overloaded `=` operator.
  CompactString& operator=(const CompactString& other) {
    if (this == &other) {
      return *this;
    }
    if (other.ptr_ != nullptr && !other.ptr_->empty()) {
      if (ptr_ != nullptr) {
        *ptr_ = *other.ptr_;
      } else {
        ptr_ = std::make_unique<std::string>(*other.ptr_);
      }
    } else {
      ptr_.reset();
    }
    return *this;
  }
  /// Overloaded `=` operator.
  CompactString& operator=(CompactString&&) noexcept = default;

  /// Overloaded `=` operator.
  CompactString& operator=(std::string s) {
    if (s.empty()) {
      ptr_.reset();
    } else if (ptr_ != nullptr) {
      *ptr_ = std::move(s);
    } else {
      ptr_ = std::make_unique<std::string>(std::move(s));
    }
    return *this;
  }
  /// Overloaded `=` operator.
  CompactString& operator=(std::string_view sv) {
    if (sv.empty()) {
      ptr_.reset();
    } else if (ptr_ != nullptr) {
      ptr_->assign(sv);
    } else {
      ptr_ = std::make_unique<std::string>(sv);
    }
    return *this;
  }
  /// Overloaded `=` operator.
  CompactString& operator=(const char* s) {
    return *this = (s != nullptr ? std::string_view(s) : std::string_view{});
  }

  /// Empty.
  [[nodiscard]] bool empty() const noexcept { return ptr_ == nullptr || ptr_->empty(); }
  /// Size.
  [[nodiscard]] size_t size() const noexcept { return ptr_ != nullptr ? ptr_->size() : 0u; }
  /// Length.
  [[nodiscard]] size_t length() const noexcept { return size(); }
  /// Data.
  [[nodiscard]] const char* data() const noexcept { return ptr_ != nullptr ? ptr_->data() : ""; }
  /// C str.
  [[nodiscard]] const char* c_str() const noexcept { return data(); }
  /// Front.
  [[nodiscard]] char front() const noexcept { return (*ptr_).front(); }
  /// Back.
  [[nodiscard]] char back() const noexcept { return (*ptr_).back(); }
  /// Subscript indexing operator.
  [[nodiscard]] char operator[](size_t i) const noexcept { return (*ptr_)[i]; }
  /// Starts with.
  [[nodiscard]] bool starts_with(std::string_view sv) const noexcept {
    return std::string_view(*this).starts_with(sv);
  }
  /// Ends with.
  [[nodiscard]] bool ends_with(std::string_view sv) const noexcept {
    return std::string_view(*this).ends_with(sv);
  }
  /// Find.
  [[nodiscard]] size_t find(std::string_view sv, size_t pos = 0) const noexcept {
    return std::string_view(*this).find(sv, pos);
  }
  /// Find.
  [[nodiscard]] size_t find(char ch, size_t pos = 0) const noexcept {
    return std::string_view(*this).find(ch, pos);
  }
  /// Substr.
  [[nodiscard]] std::string substr(size_t pos = 0, size_t count = std::string_view::npos) const {
    return std::string(std::string_view(*this).substr(pos, count));
  }

  /// Clear.
  void clear() noexcept { ptr_.reset(); }
  /// Assign.
  void assign(std::string_view sv) { *this = sv; }
  /// Push back.
  void push_back(char ch) {
    if (ptr_ == nullptr) {
      ptr_ = std::make_unique<std::string>();
    }
    ptr_->push_back(ch);
  }
  /// Append.
  void append(std::string_view sv) {
    if (sv.empty()) {
      return;
    }
    if (ptr_ == nullptr) {
      ptr_ = std::make_unique<std::string>(sv);
    } else {
      ptr_->append(sv);
    }
  }
  /// Overloaded `+=` operator.
  CompactString& operator+=(std::string_view sv) {
    append(sv);
    return *this;
  }

  /// Overloaded `std::string_view` operator.
  operator std::string_view() const noexcept {
    return ptr_ != nullptr ? std::string_view(*ptr_) : std::string_view{};
  }
  /// Overloaded `const std::string &` operator.
  operator const std::string&() const noexcept {
    if (ptr_ != nullptr) {
      return *ptr_;
    }
    static const std::string kEmpty;
    return kEmpty;
  }
  /// Str.
  [[nodiscard]] std::string Str() const { return ptr_ != nullptr ? *ptr_ : std::string{}; }

  friend void AppendFormatArg(std::string& out, const CompactString& v) {
    out.append(std::string_view(v));
  }

  friend bool operator==(const CompactString& a, const CompactString& b) noexcept {
    return std::string_view(a) == std::string_view(b);
  }
  friend bool operator==(const CompactString& a, std::string_view b) noexcept {
    return std::string_view(a) == b;
  }
  friend bool operator==(const CompactString& a, const std::string& b) noexcept {
    return std::string_view(a) == std::string_view(b);
  }
  friend bool operator==(const CompactString& a, const char* b) noexcept {
    return std::string_view(a) == (b != nullptr ? std::string_view(b) : std::string_view{});
  }
  friend std::string operator+(const CompactString& a, std::string_view b) {
    std::string out;
    out.reserve(a.size() + b.size());
    out.append(std::string_view(a));
    out.append(b);
    return out;
  }
  friend std::string operator+(std::string_view a, const CompactString& b) {
    std::string out;
    out.reserve(a.size() + b.size());
    out.append(a);
    out.append(std::string_view(b));
    return out;
  }

 private:
  std::unique_ptr<std::string> ptr_;
};

/// 8-byte lazy-allocated vector wrapper (Flyweight Empty-State / Rare-Data Pointer pattern).
/// Occupies only 8 bytes (`nullptr`) with zero heap allocation when empty; supports both
/// copyable and move-only element types and implicitly converts to `std::span<const T>` and
/// `const std::vector<T>&` for full API compatibility.
template <typename T>
class CompactVector {
 public:
  /// Type alias `value_type`.
  using value_type = T;
  /// Type alias `size_type`.
  using size_type = size_t;
  /// Type alias `difference_type`.
  using difference_type = ptrdiff_t;
  /// Type alias `reference`.
  using reference = T&;
  /// Type alias `const_reference`.
  using const_reference = const T&;
  /// Type alias `pointer`.
  using pointer = T*;
  /// Type alias `const_pointer`.
  using const_pointer = const T*;
  /// Type alias `iterator`.
  using iterator = T*;
  /// Type alias `const_iterator`.
  using const_iterator = const T*;

  CompactVector() noexcept = default;
  /// Constructs a `CompactVector` instance.
  CompactVector(std::vector<T> v) {
    if (!v.empty()) {
      ptr_ = std::make_unique<std::vector<T>>(std::move(v));
    }
  }
  /// Constructs a `CompactVector` instance.
  CompactVector(const CompactVector& other) {
    if (other.ptr_ != nullptr && !other.ptr_->empty()) {
      ptr_ = std::make_unique<std::vector<T>>(*other.ptr_);
    }
  }
  /// Default constructor for `CompactVector`.
  CompactVector(CompactVector&&) noexcept = default;

  /// Overloaded `=` operator.
  CompactVector& operator=(const CompactVector& other) {
    if (this == &other) {
      return *this;
    }
    if (other.ptr_ != nullptr && !other.ptr_->empty()) {
      if (ptr_ != nullptr) {
        *ptr_ = *other.ptr_;
      } else {
        ptr_ = std::make_unique<std::vector<T>>(*other.ptr_);
      }
    } else {
      ptr_.reset();
    }
    return *this;
  }
  /// Overloaded `=` operator.
  CompactVector& operator=(CompactVector&&) noexcept = default;

  /// Overloaded `=` operator.
  CompactVector& operator=(std::vector<T> v) {
    if (v.empty()) {
      ptr_.reset();
    } else if (ptr_ != nullptr) {
      *ptr_ = std::move(v);
    } else {
      ptr_ = std::make_unique<std::vector<T>>(std::move(v));
    }
    return *this;
  }

  /// Empty.
  [[nodiscard]] bool empty() const noexcept { return ptr_ == nullptr || ptr_->empty(); }
  /// Size.
  [[nodiscard]] size_t size() const noexcept { return ptr_ != nullptr ? ptr_->size() : 0u; }
  /// Capacity.
  [[nodiscard]] size_t capacity() const noexcept { return ptr_ != nullptr ? ptr_->capacity() : 0u; }
  /// Data.
  [[nodiscard]] T* data() noexcept { return ptr_ != nullptr ? ptr_->data() : nullptr; }
  /// Data.
  [[nodiscard]] const T* data() const noexcept { return ptr_ != nullptr ? ptr_->data() : nullptr; }
  /// Begin.
  [[nodiscard]] T* begin() noexcept { return data(); }
  /// End.
  [[nodiscard]] T* end() noexcept { return data() + size(); }
  /// Begin.
  [[nodiscard]] const T* begin() const noexcept { return data(); }
  /// End.
  [[nodiscard]] const T* end() const noexcept { return data() + size(); }
  /// Cbegin.
  [[nodiscard]] const T* cbegin() const noexcept { return data(); }
  /// Cend.
  [[nodiscard]] const T* cend() const noexcept { return data() + size(); }
  /// Subscript indexing operator.
  [[nodiscard]] T& operator[](size_t i) noexcept { return (*ptr_)[i]; }
  /// Subscript indexing operator.
  [[nodiscard]] const T& operator[](size_t i) const noexcept { return (*ptr_)[i]; }
  /// Front.
  [[nodiscard]] T& front() noexcept { return ptr_->front(); }
  /// Front.
  [[nodiscard]] const T& front() const noexcept { return ptr_->front(); }
  /// Back.
  [[nodiscard]] T& back() noexcept { return ptr_->back(); }
  /// Back.
  [[nodiscard]] const T& back() const noexcept { return ptr_->back(); }

  /// Clear.
  void clear() noexcept { ptr_.reset(); }
  /// Pop back.
  void pop_back() noexcept {
    if (ptr_ != nullptr && !ptr_->empty()) {
      ptr_->pop_back();
    }
  }
  /// Reserve.
  void reserve(size_t n) {
    if (n == 0) {
      return;
    }
    Ensure().reserve(n);
  }
  /// Resize.
  void resize(size_t n) {
    if (n == 0) {
      ptr_.reset();
      return;
    }
    Ensure().resize(n);
  }
  /// Push back.
  void push_back(const T& value) { Ensure().push_back(value); }
  /// Push back.
  void push_back(T&& value) { Ensure().push_back(std::move(value)); }
  /// Emplace back.
  template <typename... Args>
  T& emplace_back(Args&&... args) {
    return Ensure().emplace_back(std::forward<Args>(args)...);
  }

  /// Mutable vec.
  [[nodiscard]] std::vector<T>& MutableVec() { return Ensure(); }

  /// Overloaded `std::span< const T >` operator.
  operator std::span<const T>() const noexcept { return {data(), size()}; }
  /// Overloaded `std::span< T >` operator.
  operator std::span<T>() noexcept { return {data(), size()}; }
  /// Overloaded `const std::vector< T > &` operator.
  operator const std::vector<T>&() const noexcept {
    if (ptr_ != nullptr) {
      return *ptr_;
    }
    static const std::vector<T> kEmpty;
    return kEmpty;
  }

 private:
  std::vector<T>& Ensure() {
    if (ptr_ == nullptr) {
      ptr_ = std::make_unique<std::vector<T>>();
    }
    return *ptr_;
  }

  std::unique_ptr<std::vector<T>> ptr_;
};

/// 8-byte lazy-allocated optional wrapper (Rare-Data Pointer pattern).
/// Occupies only 8 bytes when disengaged instead of `sizeof(T) + align`.
template <typename T>
class CompactOptional {
 public:
  CompactOptional() noexcept = default;
  /// Constructs a `CompactOptional` instance.
  CompactOptional(std::nullopt_t) noexcept {}
  /// Constructs a `CompactOptional` instance.
  CompactOptional(T value) : ptr_(std::make_unique<T>(std::move(value))) {}
  /// Constructs a `CompactOptional` instance.
  CompactOptional(std::optional<T> opt) {
    if (opt.has_value()) {
      ptr_ = std::make_unique<T>(std::move(*opt));
    }
  }
  /// Constructs a `CompactOptional` instance.
  CompactOptional(const CompactOptional& other)
    requires std::copy_constructible<T>
  {
    if (other.ptr_ != nullptr) {
      ptr_ = std::make_unique<T>(*other.ptr_);
    }
  }
  /// Default constructor for `CompactOptional`.
  CompactOptional(CompactOptional&&) noexcept = default;

  /// Overloaded `=` operator.
  CompactOptional& operator=(const CompactOptional& other)
    requires std::copy_constructible<T>
  {
    if (this == &other) {
      return *this;
    }
    if (other.ptr_ != nullptr) {
      if (ptr_ != nullptr) {
        *ptr_ = *other.ptr_;
      } else {
        ptr_ = std::make_unique<T>(*other.ptr_);
      }
    } else {
      ptr_.reset();
    }
    return *this;
  }
  /// Overloaded `=` operator.
  CompactOptional& operator=(CompactOptional&&) noexcept = default;
  /// Overloaded `=` operator.
  CompactOptional& operator=(std::nullopt_t) noexcept {
    ptr_.reset();
    return *this;
  }
  /// Overloaded `=` operator.
  CompactOptional& operator=(T value) {
    if (ptr_ != nullptr) {
      *ptr_ = std::move(value);
    } else {
      ptr_ = std::make_unique<T>(std::move(value));
    }
    return *this;
  }
  /// Overloaded `=` operator.
  CompactOptional& operator=(std::optional<T> opt) {
    if (opt.has_value()) {
      *this = std::move(*opt);
    } else {
      ptr_.reset();
    }
    return *this;
  }

  /// Has value.
  [[nodiscard]] bool has_value() const noexcept { return ptr_ != nullptr; }
  /// Boolean validity conversion operator.
  explicit operator bool() const noexcept { return ptr_ != nullptr; }
  /// Overloaded `*` operator.
  [[nodiscard]] T& operator*() noexcept { return *ptr_; }
  /// Overloaded `*` operator.
  [[nodiscard]] const T& operator*() const noexcept { return *ptr_; }
  /// Overloaded `->` operator.
  [[nodiscard]] T* operator->() noexcept { return ptr_.get(); }
  /// Overloaded `->` operator.
  [[nodiscard]] const T* operator->() const noexcept { return ptr_.get(); }
  /// Value.
  [[nodiscard]] T& value() noexcept { return *ptr_; }
  /// Value.
  [[nodiscard]] const T& value() const noexcept { return *ptr_; }
  /// Reset.
  void reset() noexcept { ptr_.reset(); }
  /// Emplace.
  template <typename... Args>
  T& emplace(Args&&... args) {
    ptr_ = std::make_unique<T>(std::forward<Args>(args)...);
    return *ptr_;
  }

 private:
  std::unique_ptr<T> ptr_;
};

/// Complete IEEE 1800-2023 token taxonomy used by Lexer, Preprocessor, and Parser.
enum class TokenKind : uint8_t {
  kEof = 0,
  kInvalid,

  // Identifiers & literals
  kIdent,        ///< Simple or escaped identifier (`foo`, `\bus[0] `)
  kSystemIdent,  ///< System task/function identifier (`$display`, `$clog2`)
  kDirective,    ///< Compiler directive starting with backtick (`` `define ``)
  kIntLiteral,   ///< Decimal or based integer literal (`42`, `8'hA5`, `'0`, `'1`, `'x`, `'z`)
  kRealLiteral,  ///< Floating-point literal (`1.5`, `1e-3`)
  kTimeLiteral,  ///< Time literal (`10ns`, `1step`, `5ps`)
  kStringLiteral,

  // Punctuation & delimiters
  kLParen,       ///< (
  kRParen,       ///< )
  kLBracket,     ///< [
  kRBracket,     ///< ]
  kLBrace,       ///< {
  kRBrace,       ///< }
  kTickLBrace,   ///< '{
  kSemicolon,    ///< ;
  kColon,        ///< :
  kDoubleColon,  ///< `::`
  kComma,        ///< `,`
  kDot,          ///< `.` (member select)
  kDotStar,      ///< `.*` (wildcard port connection)
  kQuestion,     ///< ?
  kAt,           ///< @
  kHash,         ///< #
  kDoubleHash,   ///< ##
  kDollar,       ///< $
  kTick,         ///< '

  // Operators
  kAssign,          ///< =
  kPlus,            ///< +
  kMinus,           ///< -
  kStar,            ///< *
  kPower,           ///< **
  kSlash,           ///< /
  kPercent,         ///< %
  kAmp,             ///< &
  kPipe,            ///< |
  kCaret,           ///< ^
  kTilde,           ///< ~
  kBang,            ///< !
  kTildeAmp,        ///< ~&
  kTildePipe,       ///< ~|
  kTildeCaret,      ///< ~^ or ^~
  kAmpAmp,          ///< &&
  kPipePipe,        ///< ||
  kPipeArrow,       ///< |-> (SVA overlapping implication)
  kPipeEqArrow,     ///< |=> (SVA non-overlapping implication)
  kEqEq,            ///< ==
  kBangEq,          ///< !=
  kEqEqEq,          ///< ===
  kBangEqEq,        ///< !==
  kEqEqQ,           ///< ==?
  kBangEqQ,         ///< !=?
  kLt,              ///< <
  kLe,              ///< <=
  kGt,              ///< >
  kGe,              ///< >=
  kShl,             ///< <<
  kShr,             ///< >>
  kAShl,            ///< <<<
  kAShr,            ///< >>>
  kPlusPlus,        ///< ++
  kMinusMinus,      ///< --
  kPlusEq,          ///< +=
  kMinusEq,         ///< -=
  kStarEq,          ///< *=
  kSlashEq,         ///< /=
  kPercentEq,       ///< %=
  kAmpEq,           ///< &=
  kPipeEq,          ///< |=
  kCaretEq,         ///< ^=
  kShlEq,           ///< <<=
  kShrEq,           ///< >>=
  kAShlEq,          ///< <<<=
  kAShrEq,          ///< >>>=
  kPlusColon,       ///< +:
  kMinusColon,      ///< -:
  kPlusColonMinus,  ///< +:-
  kPlusColonPct,    ///< +:%
  kColonEq,         ///< :=
  kColonSlash,      ///< :/
  kEqArrow,         ///< =>
  kArrow,           ///< ->
  kDoubleArrow,     ///< ->>
  kEquiv,           ///< <->

  // Keywords — Design structure
  kKwModule,
  kKwEndmodule,
  kKwInterface,
  kKwEndinterface,
  kKwModport,
  kKwClocking,
  kKwEndclocking,
  kKwPackage,
  kKwEndpackage,
  kKwProgram,
  kKwEndprogram,
  kKwClass,
  kKwEndclass,
  kKwExtends,
  kKwVirtual,
  kKwPure,
  kKwExtern,
  kKwNew,
  kKwSuper,
  kKwThis,
  kKwNull,
  kKwImport,
  kKwExport,
  kKwContext,
  kKwTypedef,
  kKwStruct,
  kKwUnion,
  kKwEnum,
  kKwPacked,
  kKwTagged,
  kKwMatches,

  // Keywords — Directions, lifetimes & qualifiers
  kKwInput,
  kKwOutput,
  kKwInout,
  kKwRef,
  kKwConst,
  kKwStatic,
  kKwAutomatic,
  kKwLocal,
  kKwProtected,
  kKwSigned,
  kKwUnsigned,
  kKwParameter,
  kKwLocalparam,
  kKwGenvar,
  kKwGenerate,
  kKwEndgenerate,

  // Keywords — Data & net types
  kKwLogic,
  kKwReg,
  kKwBit,
  kKwWire,
  kKwUwire,
  kKwTri,
  kKwTri0,
  kKwTri1,
  kKwTriand,
  kKwTrior,
  kKwTrireg,
  kKwWand,
  kKwWor,
  kKwSupply0,
  kKwSupply1,
  kKwInteger,
  kKwInt,
  kKwShortint,
  kKwLongint,
  kKwByte,
  kKwTime,
  kKwRealtime,
  kKwReal,
  kKwShortreal,
  kKwString,
  kKwEvent,
  kKwChandle,
  kKwVoid,
  kKwVar,
  kKwType,

  // Keywords — Processes, assignments & control flow
  kKwAssign,
  kKwDeassign,
  kKwForce,
  kKwRelease,
  kKwInitial,
  kKwFinal,
  kKwAlways,
  kKwAlwaysComb,
  kKwAlwaysFf,
  kKwAlwaysLatch,
  kKwBegin,
  kKwEnd,
  kKwFork,
  kKwJoin,
  kKwJoinAny,
  kKwJoinNone,
  kKwWait,
  kKwDisable,
  kKwIf,
  kKwElse,
  kKwUnique,
  kKwUnique0,
  kKwPriority,
  kKwCase,
  kKwCasex,
  kKwCasez,
  kKwInside,
  kKwDefault,
  kKwEndcase,
  kKwFor,
  kKwForeach,
  kKwWhile,
  kKwDo,
  kKwRepeat,
  kKwForever,
  kKwReturn,
  kKwBreak,
  kKwContinue,
  kKwFunction,
  kKwEndfunction,
  kKwTask,
  kKwEndtask,
  kKwPosedge,
  kKwNegedge,
  kKwEdge,
  kKwOr,
  kKwIff,
  kKwWith,

  // Keywords — Gate primitives (IEEE 1800 §28)
  kKwAnd,
  kKwNand,
  kKwNor,
  kKwXor,
  kKwXnor,
  kKwBuf,
  kKwNot,
  kKwBufif0,
  kKwBufif1,
  kKwNotif0,
  kKwNotif1,

  // Keywords — Assertions & explicitly rejected non-sim-only HVL constructs
  kKwAssert,
  kKwAssume,
  kKwCover,
  kKwProperty,
  kKwEndproperty,
  kKwSequence,
  kKwEndsequence,
  kKwRand,
  kKwRandc,
  kKwConstraint,
  kKwCovergroup,
  kKwEndgroup,
  kKwCoverpoint,
  kKwCross,
};

/// Classification of non-semantic source trivia attached to tokens in lossless mode.
enum class TriviaKind : uint8_t {
  kWhitespace = 0,
  kNewline = 1,
  kLineComment = 2,
  kBlockComment = 3,
  kAttribute = 4,
};

/// Single lossless trivia slice preceding a token.
struct TriviaPiece {
  /// Text.
  std::string text;
  /// 0-based starting byte offset.
  uint32_t byte_offset = 0;
  /// Discriminator kind tag.
  TriviaKind kind = TriviaKind::kWhitespace;
};

/// Single lexed or macro-expanded SystemVerilog token.
///
/// Cold lossless-trivia fields (`raw_text`, `leading_trivia`) use 8-byte lazy-allocated
/// wrappers so standard preprocessing and parsing pay zero heap allocation and a compact
/// 80-byte token layout.
struct Token {
  /// Text.
  std::string text;
  /// Exact source spelling when `LexOptions::capture_trivia` is enabled and it differs from `text`
  /// (e.g. quoted string literals or escaped identifiers).
  CompactString raw_text;
  /// Leading whitespace/comments/attributes captured when `LexOptions::capture_trivia` is true.
  CompactVector<TriviaPiece> leading_trivia;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
  uint32_t expansion_id = 0;  ///< 1-based `SourceManager` macro expansion chain ID (`0` = none).
  uint32_t byte_offset = 0;   ///< 0-based byte offset in the scanned buffer.
  uint32_t byte_length = 0;   ///< Byte length in the scanned buffer.
  /// Discriminator kind tag.
  TokenKind kind = TokenKind::kEof;
  /// At line start.
  bool at_line_start = false;
  bool is_triple_quoted = false;  ///< True for IEEE 1800-2023 §5.9 `"""..."""` string literals.

  /// Returns `true` when is.
  [[nodiscard]] bool Is(TokenKind k) const noexcept { return kind == k; }
  /// Returns `true` when is eof.
  [[nodiscard]] bool IsEof() const noexcept { return kind == TokenKind::kEof; }
};

static_assert(sizeof(Token) <= 56 + sizeof(std::string),
              "Token must remain compact (<= 56 + sizeof(std::string) bytes)");

/// Reconstructs exact original source bytes from a token stream lexed with `capture_trivia = true`.
[[nodiscard]] std::string ReconstructSource(std::span<const Token> tokens);

/// Returns a human-readable token name for parser error messages.
[[nodiscard]] std::string_view TokenKindName(TokenKind kind) noexcept;

/// Looks up an IEEE 1800-2023 keyword, returning `TokenKind::kIdent` if not a keyword.
[[nodiscard]] TokenKind LookupKeyword(std::string_view text) noexcept;

}  // namespace sv::syntax
