#pragma once

#include "sv/base/error.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

/// Normalizes elaborated `program` (§24) and `checker` (§17) instances:
/// - Propagates `is_program` and `is_checker` metadata onto `ElaboratedInstance`.
/// - Defaults directionless `checker` formal ports to `PortDir::kInput`.
Status NormalizeProgramAndCheckerInstance(const ModuleDecl& mod, ElaboratedInstance& out);

}  // namespace sv::sema::detail
