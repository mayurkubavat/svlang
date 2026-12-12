// =============================================================================
// elab_program_checker.cpp — IEEE 1800-2023 §24 Program & §17 Checker Elaboration
// =============================================================================

#include "elab_program_checker.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

Status NormalizeProgramAndCheckerInstance(const ModuleDecl& mod, ElaboratedInstance& out) {
  out.is_program = mod.is_program;
  out.is_checker = mod.is_checker;

  if (mod.is_checker) {
    for (ElaboratedSignal& port : out.ports) {
      if (port.port_dir == PortDir::kNone) {
        port.port_dir = PortDir::kInput;
      }
    }
  }
  return OkStatus();
}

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
