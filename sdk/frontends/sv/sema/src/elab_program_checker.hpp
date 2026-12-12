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

/// Normalizes elaborated `program` (§24) and `checker` (§17) metadata on a
/// `CanonicalInstanceBody` Flyweight before caching.
Status NormalizeProgramAndCheckerBody(const ModuleDecl& mod, CanonicalInstanceBody& body);

}  // namespace sv::sema::detail
