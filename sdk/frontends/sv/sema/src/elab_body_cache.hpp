/// @file
/// @brief Internal declaration of the `CanonicalInstanceBody` flyweight specialization cache.
///
/// Invariant: internal to `sv::sema`; never installed as a public header.

// =============================================================================
// elab_body_cache.hpp — Flyweight Canonical Module-Body Cache Helpers
// =============================================================================

#pragma once

#include <memory>
#include <string>

#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

/// Materializes an `ElaboratedInstance` from an immutable `CanonicalInstanceBody`
/// Flyweight and stamps instance-specific hierarchy fields.
[[nodiscard]] ElaboratedInstance MaterializeInstanceFromBody(
    const std::shared_ptr<const CanonicalInstanceBody>& body, std::string inst_name,
    std::string full_path, const syntax::ModuleInstDecl* inst_ast);

}  // namespace sv::sema::detail
