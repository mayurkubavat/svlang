/// @file
/// @brief Canonical 128-bit BLAKE3 Type & Class Specialization GUIDs.
///
/// Computes deterministic, span-free, AST-pointer-free 128-bit identities for
/// elaborated SystemVerilog types, signals, aggregate compile-time constants,
/// and parameterized class specializations per IEEE 1800-2023 §6.22.1:
///   - Structural types (integral vectors, predefined integers, reals, strings,
///     events, chandles, void) ignore `typedef` alias names and declaring scope.
///   - Nominal types (`enum`, `struct`, `union`, `class`, `interface`,
///     `virtual interface`, user-defined `nettype`) include their canonical
///     declaring scope plus full structural layout and members.
///   - `ComputeStructuralTypeGUID` provides layout-pure bit-equivalence hashing
///     ignoring nominal scope and type names.

#pragma once

#include <span>
#include <string_view>
#include <utility>

#include "sv/base/hash.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::sema {

/// Canonical 128-bit BLAKE3 type identity GUID.
using TypeGUID = StableHash128;

/// Computes a deterministic 128-bit BLAKE3 digest over an `AggregateConstValue`.
[[nodiscard]] StableHash128 ComputeAggregateConstHash128(const AggregateConstValue& val) noexcept;

/// Returns true when `rt` carries nominal type identity per IEEE 1800-2023 §6.22.1
/// (`enum`, `struct`, `union`, `class`/`interface` named handle, `virtual interface`,
/// or user-defined `nettype`).
[[nodiscard]] bool IsNominalType(const ResolvedType& rt) noexcept;

/// Computes the canonical IEEE 1800-2023 §6.22.1 128-bit `TypeGUID` for `rt`.
///
/// Structural types ignore `canonical_scope` and typedef names; nominal types
/// (`enum`, `struct`, `union`, `class`, `interface`, `virtual interface`, and
/// user-defined `nettype`) fold `canonical_scope` together with their full
/// structural layout and member definitions. Zero `SourceLoc`, `FileId`, or
/// AST pointer values enter the digest.
[[nodiscard]] TypeGUID ComputeTypeGUID(const ResolvedType& rt,
                                       std::string_view canonical_scope = {}) noexcept;

/// Derives a canonical `TypeGUID` when `added_packed_dims` are prepended onto a
/// resolved base type (preserving nominal base identity from `base_guid` when
/// `base_was_nominal` is true, and normalizing structural integral types otherwise).
[[nodiscard]] TypeGUID DerivePackedArrayTypeGUID(
    const ResolvedType& rt, const TypeGUID& base_guid,
    std::span<const std::pair<int32_t, int32_t>> added_packed_dims, bool base_was_nominal) noexcept;

/// Derives a canonical `TypeGUID` when `added_unpacked_dims` are prepended onto a
/// resolved base type (preserving nominal base identity from `base_guid` when
/// `IsNominalType(rt)` is true, and computing structural `ComputeTypeGUID(rt)` otherwise).
[[nodiscard]] TypeGUID DeriveUnpackedArrayTypeGUID(
    const ResolvedType& rt, const TypeGUID& base_guid,
    std::span<const ResolvedUnpackedDim> added_unpacked_dims) noexcept;

/// Computes a layout-pure 128-bit structural bit-equivalence GUID for `rt`,
/// ignoring declaring scope, nominal type names, net kinds, and enum labels.
[[nodiscard]] TypeGUID ComputeStructuralTypeGUID(const ResolvedType& rt) noexcept;

/// Computes a canonical 128-bit GUID for an `ElaboratedSignal` (combining port
/// direction, lifetime/untyped flags, type identity, and unpacked dimensions).
[[nodiscard]] TypeGUID ComputeSignalTypeGUID(const ElaboratedSignal& sig,
                                             std::string_view canonical_scope = {}) noexcept;

/// Computes a canonical 128-bit GUID for a parameterized `ClassSpecialization`.
[[nodiscard]] TypeGUID ComputeClassGUID(const ClassSpecialization& spec,
                                        std::string_view declaring_scope = {}) noexcept;

/// Computes a canonical 128-bit GUID for a `ClassDecl` surface declaration.
[[nodiscard]] TypeGUID ComputeClassDeclGUID(const ClassDecl& cls,
                                            std::string_view declaring_scope = {}) noexcept;

}  // namespace sv::sema
