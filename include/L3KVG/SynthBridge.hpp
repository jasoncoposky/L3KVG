#pragma once

#include "L3KVG/ShardPushdown.hpp"

#include "dendron/synth.hpp"

#include "buffer.hpp"

#include <memory>
#include <string_view>

namespace l3kvg {

inline constexpr std::string_view kSynthProfilePredicate = "l3kvg.predicate.v1";
inline constexpr std::string_view kSynthProfileLens = "l3kvg.lens.v1";
inline constexpr std::string_view kSynthProfileActiveType = "l3kvg.active_type.v1";

/// Idempotently registers L3KVG's three synthesis profiles (`l3kvg.predicate.v1`,
/// `l3kvg.lens.v1`, `l3kvg.active_type.v1`) into `reg` using Dendron's canonical
/// schemas, read-only/state-mutating governance tiers, and dry-run evaluators.
void register_l3kvg_synth_profiles(dendron::synth::SynthesisRegistry& reg);

/// Verifies an APPROVED `l3kvg.predicate.v1` ExecutableBundle fail-closed and
/// compiles it into an immutable, thread-safe `CompiledShardPredicate`.
///
/// Production enforcement (fail-closed):
/// - Forces `opts.allow_verified_only = false` (strictly requires `BundleStatus::Approved`).
/// - Verifies exact profile `"l3kvg.predicate.v1"` and `default_active_schema()->fingerprint()`.
/// - Verifies cryptographic seal (keyed by default via `opts.require_keyed_seal`).
/// - Verifies `artifact_kind == ArtifactKind::AstModule`.
/// - Verifies `exec_limits <= opts.max_allowed_limits` and compiled bytecode instruction
///   count `<= view.exec_limits.max_bytecode_ops`.
[[nodiscard]] dendron::Result<std::shared_ptr<const CompiledShardPredicate>>
compile_verified_predicate_bundle(
    lite3cpp::BufferView bundle_view,
    const dendron::synth::IBundleSealer& sealer,
    dendron::synth::UnpackOptions opts = {},
    const dendron::ActiveType* active_type = nullptr);

}  // namespace l3kvg
