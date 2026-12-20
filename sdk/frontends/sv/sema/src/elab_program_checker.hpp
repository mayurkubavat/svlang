/// @file
/// @brief Internal declarations for `program` and `checker` body normalization.
///
/// Invariant: internal to `sv::sema`; never installed as a public header.

#pragma once

#include "sv/base/error.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

/// Normalizes elaborated `program` (§24) and `checker` (§17) metadata on a
/// `CanonicalInstanceBody` Flyweight before caching.
Status NormalizeProgramAndCheckerBody(const ModuleDecl& mod, CanonicalInstanceBody& body);

}  // namespace sv::sema::detail
