/// @file
/// @brief IEEE 1800-2023 §24 `program` and §17 `checker` instance normalization.
///
/// Invariant: propagates `is_program`/`is_checker` metadata and defaults directionless checker
/// ports to `kInput`.

// =============================================================================
// elab_program_checker.cpp — IEEE 1800-2023 §24 Program & §17 Checker Elaboration
// =============================================================================

#include "elab_program_checker.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

Status NormalizeProgramAndCheckerBody(const ModuleDecl& mod, CanonicalInstanceBody& body) {
  body.is_program = mod.is_program;
  body.is_checker = mod.is_checker;

  if (mod.is_checker) {
    for (ElaboratedSignal& port : body.ports) {
      if (port.port_dir == PortDir::kNone) {
        port.port_dir = PortDir::kInput;
      }
    }
  }
  return OkStatus();
}

}  // namespace sv::sema::detail
