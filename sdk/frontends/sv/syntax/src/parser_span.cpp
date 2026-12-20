/// @file
/// @brief AST source-span propagation and token-range anchoring helpers for `Parser`.
///
/// Invariant: computes monotonic `[start_offset, end_offset)` byte spans.

#include "parser_internal.hpp"

namespace sv::syntax::detail {

bool IsDirectionToken(TokenKind k) noexcept {
  return k == TokenKind::kKwInput || k == TokenKind::kKwOutput || k == TokenKind::kKwInout ||
         k == TokenKind::kKwRef;
}

PortDir TokenToPortDir(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwInput:
      return PortDir::kInput;
    case TokenKind::kKwOutput:
      return PortDir::kOutput;
    case TokenKind::kKwInout:
      return PortDir::kInout;
    case TokenKind::kKwRef:
      return PortDir::kRef;
    default:
      return PortDir::kNone;
  }
}

bool IsNetKindToken(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwWire:
    case TokenKind::kKwUwire:
    case TokenKind::kKwTri:
    case TokenKind::kKwTri0:
    case TokenKind::kKwTri1:
    case TokenKind::kKwTriand:
    case TokenKind::kKwTrior:
    case TokenKind::kKwTrireg:
    case TokenKind::kKwWand:
    case TokenKind::kKwWor:
    case TokenKind::kKwSupply0:
    case TokenKind::kKwSupply1:
      return true;
    default:
      return false;
  }
}

NetKind TokenToNetKind(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwWire:
      return NetKind::kWire;
    case TokenKind::kKwUwire:
      return NetKind::kUwire;
    case TokenKind::kKwTri:
      return NetKind::kTri;
    case TokenKind::kKwTri0:
      return NetKind::kTri0;
    case TokenKind::kKwTri1:
      return NetKind::kTri1;
    case TokenKind::kKwTriand:
      return NetKind::kTriand;
    case TokenKind::kKwTrior:
      return NetKind::kTrior;
    case TokenKind::kKwTrireg:
      return NetKind::kTrireg;
    case TokenKind::kKwWand:
      return NetKind::kWand;
    case TokenKind::kKwWor:
      return NetKind::kWor;
    case TokenKind::kKwSupply0:
      return NetKind::kSupply0;
    case TokenKind::kKwSupply1:
      return NetKind::kSupply1;
    default:
      return NetKind::kNone;
  }
}

bool IsBuiltinTypeStart(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwLogic:
    case TokenKind::kKwReg:
    case TokenKind::kKwBit:
    case TokenKind::kKwInteger:
    case TokenKind::kKwInt:
    case TokenKind::kKwShortint:
    case TokenKind::kKwLongint:
    case TokenKind::kKwByte:
    case TokenKind::kKwTime:
    case TokenKind::kKwRealtime:
    case TokenKind::kKwReal:
    case TokenKind::kKwShortreal:
    case TokenKind::kKwString:
    case TokenKind::kKwEvent:
    case TokenKind::kKwChandle:
    case TokenKind::kKwVoid:
    case TokenKind::kKwStruct:
    case TokenKind::kKwUnion:
    case TokenKind::kKwEnum:
    case TokenKind::kKwVirtual:
    case TokenKind::kKwVar:
    case TokenKind::kKwType:
    case TokenKind::kKwSigned:
    case TokenKind::kKwUnsigned:
      return true;
    default:
      return IsNetKindToken(k);
  }
}

bool IsGateKindToken(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwAnd:
    case TokenKind::kKwNand:
    case TokenKind::kKwOr:
    case TokenKind::kKwNor:
    case TokenKind::kKwXor:
    case TokenKind::kKwXnor:
    case TokenKind::kKwBuf:
    case TokenKind::kKwNot:
    case TokenKind::kKwBufif0:
    case TokenKind::kKwBufif1:
    case TokenKind::kKwNotif0:
    case TokenKind::kKwNotif1:
      return true;
    default:
      return false;
  }
}

GateKind TokenToGateKind(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kKwAnd:
      return GateKind::kAnd;
    case TokenKind::kKwNand:
      return GateKind::kNand;
    case TokenKind::kKwOr:
      return GateKind::kOr;
    case TokenKind::kKwNor:
      return GateKind::kNor;
    case TokenKind::kKwXor:
      return GateKind::kXor;
    case TokenKind::kKwXnor:
      return GateKind::kXnor;
    case TokenKind::kKwBuf:
      return GateKind::kBuf;
    case TokenKind::kKwNot:
      return GateKind::kNot;
    case TokenKind::kKwBufif0:
      return GateKind::kBufif0;
    case TokenKind::kKwBufif1:
      return GateKind::kBufif1;
    case TokenKind::kKwNotif0:
      return GateKind::kNotif0;
    case TokenKind::kKwNotif1:
      return GateKind::kNotif1;
    default:
      return GateKind::kBufif1;
  }
}

std::optional<BinaryOp> TokenToCompoundOp(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kPlusEq:
      return BinaryOp::kAdd;
    case TokenKind::kMinusEq:
      return BinaryOp::kSub;
    case TokenKind::kStarEq:
      return BinaryOp::kMul;
    case TokenKind::kSlashEq:
      return BinaryOp::kDiv;
    case TokenKind::kPercentEq:
      return BinaryOp::kMod;
    case TokenKind::kAmpEq:
      return BinaryOp::kBitAnd;
    case TokenKind::kPipeEq:
      return BinaryOp::kBitOr;
    case TokenKind::kCaretEq:
      return BinaryOp::kBitXor;
    case TokenKind::kShlEq:
      return BinaryOp::kShl;
    case TokenKind::kShrEq:
      return BinaryOp::kShr;
    case TokenKind::kAShlEq:
      return BinaryOp::kAShl;
    case TokenKind::kAShrEq:
      return BinaryOp::kAShr;
    default:
      return std::nullopt;
  }
}

std::optional<InfixInfo> LookupInfix(TokenKind k) noexcept {
  switch (k) {
    case TokenKind::kPipePipe:
      return InfixInfo{.prec = 2, .op = BinaryOp::kLogOr};
    case TokenKind::kAmpAmp:
      return InfixInfo{.prec = 3, .op = BinaryOp::kLogAnd};
    case TokenKind::kPipe:
      return InfixInfo{.prec = 4, .op = BinaryOp::kBitOr};
    case TokenKind::kCaret:
      return InfixInfo{.prec = 5, .op = BinaryOp::kBitXor};
    case TokenKind::kTildeCaret:
      return InfixInfo{.prec = 5, .op = BinaryOp::kBitXnor};
    case TokenKind::kAmp:
      return InfixInfo{.prec = 6, .op = BinaryOp::kBitAnd};
    case TokenKind::kEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kEq};
    case TokenKind::kBangEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kNeq};
    case TokenKind::kEqEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kCaseEq};
    case TokenKind::kBangEqEq:
      return InfixInfo{.prec = 7, .op = BinaryOp::kCaseNeq};
    case TokenKind::kEqEqQ:
      return InfixInfo{.prec = 7, .op = BinaryOp::kWildEq};
    case TokenKind::kBangEqQ:
      return InfixInfo{.prec = 7, .op = BinaryOp::kWildNeq};
    case TokenKind::kLt:
      return InfixInfo{.prec = 8, .op = BinaryOp::kLt};
    case TokenKind::kLe:
      return InfixInfo{.prec = 8, .op = BinaryOp::kLe};
    case TokenKind::kGt:
      return InfixInfo{.prec = 8, .op = BinaryOp::kGt};
    case TokenKind::kGe:
      return InfixInfo{.prec = 8, .op = BinaryOp::kGe};
    case TokenKind::kShl:
      return InfixInfo{.prec = 9, .op = BinaryOp::kShl};
    case TokenKind::kShr:
      return InfixInfo{.prec = 9, .op = BinaryOp::kShr};
    case TokenKind::kAShl:
      return InfixInfo{.prec = 9, .op = BinaryOp::kAShl};
    case TokenKind::kAShr:
      return InfixInfo{.prec = 9, .op = BinaryOp::kAShr};
    case TokenKind::kPlus:
      return InfixInfo{.prec = 10, .op = BinaryOp::kAdd};
    case TokenKind::kMinus:
      return InfixInfo{.prec = 10, .op = BinaryOp::kSub};
    case TokenKind::kStar:
      return InfixInfo{.prec = 11, .op = BinaryOp::kMul};
    case TokenKind::kSlash:
      return InfixInfo{.prec = 11, .op = BinaryOp::kDiv};
    case TokenKind::kPercent:
      return InfixInfo{.prec = 11, .op = BinaryOp::kMod};
    case TokenKind::kPower:
      return InfixInfo{.prec = 12, .op = BinaryOp::kPow};
    default:
      return std::nullopt;
  }
}

}  // namespace sv::syntax::detail
