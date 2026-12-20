#pragma once

#include "dendron/active_lite3.hpp"
#include "dendron/ast.hpp"
#include "dendron/bytecode.hpp"
#include "dendron/engine.hpp"
#include "dendron/lens_lite3.hpp"
#include "dendron/schema.hpp"
#include "dendron/types.hpp"

#include "buffer.hpp"
#include "engine/credential_manager.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace l3kvg {

class Engine;

/// Pre-compiled, immutable, thread-safe Dendron BytecodeVM predicate evaluated
/// directly over zero-copy `lite3cpp::BufferView` records with 0 hot-path allocations.
///
/// Uses `dendron::default_lens_schema()` (`core.*` + `lite3.lens@1`), so predicates
/// can use `lite3.lens.get`, `lite3.lens.has`, `lite3.lens.ctx_get`, plus all
/// `core.logic.*`, `core.cmp.*`, and `core.arith.*` ops, and are validated against
/// `schema_fingerprint` on compile/decode.
class CompiledShardPredicate {
public:
    [[nodiscard]] static dendron::Result<std::shared_ptr<const CompiledShardPredicate>> compile(
        const dendron::AstModule& raw_ast,
        std::shared_ptr<const dendron::Schema> schema = nullptr,
        dendron::ExecLimits limits = {},
        const dendron::ActiveType* active_type = nullptr);

    [[nodiscard]] static dendron::Result<std::shared_ptr<const CompiledShardPredicate>> compile_json(
        std::string_view json,
        std::shared_ptr<const dendron::Schema> schema = nullptr,
        dendron::ExecLimits limits = {},
        const dendron::ActiveType* active_type = nullptr);

    [[nodiscard]] static dendron::Result<std::shared_ptr<const CompiledShardPredicate>> compile_lite3(
        const lite3cpp::Buffer& buf,
        std::shared_ptr<const dendron::Schema> schema = nullptr,
        dendron::ExecLimits limits = {},
        const dendron::ActiveType* active_type = nullptr);

    /// Evaluates the predicate on a zero-copy Lite3 record `BufferView` using a
    /// caller-owned `dendron::EvalFrame` (0 heap allocations on the hot path).
    /// Fail-closed: returns `false` on any runtime error or non-truthy result.
    [[nodiscard]] bool matches(lite3cpp::BufferView record_view,
                               dendron::EvalFrame& frame,
                               lite3cpp::BufferView ctx = {}) const noexcept;

    /// Convenience overload with a stack-allocated `dendron::EvalFrame`.
    [[nodiscard]] bool matches(lite3cpp::BufferView record_view,
                               lite3cpp::BufferView ctx = {}) const noexcept;

    [[nodiscard]] uint64_t schema_fingerprint() const noexcept {
        return schema_ ? schema_->fingerprint() : 0;
    }
    [[nodiscard]] const std::shared_ptr<const dendron::Schema>& schema() const noexcept {
        return schema_;
    }
    [[nodiscard]] const std::shared_ptr<const dendron::BytecodeProgram>& program() const noexcept {
        return program_;
    }

private:
    CompiledShardPredicate(std::shared_ptr<const dendron::Schema> schema,
                           std::shared_ptr<const dendron::ExecutionEngine> engine,
                           std::shared_ptr<const dendron::AstModule> ast,
                           std::shared_ptr<const dendron::BytecodeProgram> program,
                           dendron::ExecLimits limits) noexcept
        : schema_(std::move(schema)),
          engine_(std::move(engine)),
          ast_(std::move(ast)),
          program_(std::move(program)),
          limits_(limits) {}

    std::shared_ptr<const dendron::Schema> schema_;
    std::shared_ptr<const dendron::ExecutionEngine> engine_;
    std::shared_ptr<const dendron::AstModule> ast_;
    std::shared_ptr<const dendron::BytecodeProgram> program_;
    dendron::ExecLimits limits_{};
};

struct ShardScanRequest {
    std::string prefix;
    std::string start_key;
    size_t limit = 1000;
    uint32_t principal_id = l3kv::INTERNAL_UID;
    std::shared_ptr<const CompiledShardPredicate> predicate;
    std::shared_ptr<const dendron::CompiledLens> projection_lens;
    lite3cpp::BufferView ctx{};
    bool parallel = true;
};

struct ShardScanResult {
    std::vector<std::pair<std::string, lite3cpp::Buffer>> rows;
    uint64_t records_scanned = 0;
    uint64_t records_matched = 0;
    uint64_t shards_visited = 0;

    /// Packs `{records_scanned, records_matched, shards_visited, rows: [{key, value_bytes}, ...]}`
    /// into a binary Lite3 buffer for zero-copy wire transport.
    [[nodiscard]] lite3cpp::Buffer to_lite3_buffer() const;
};

enum class AggKind : uint8_t {
    Count = 0,
    Sum = 1,
    Avg = 2,
    Min = 3,
    Max = 4,
};

struct AggMetricSpec {
    std::string name;
    AggKind kind = AggKind::Count;
    std::string value_path;     ///< Dotted Lite3 field path (empty for COUNT(*))
    std::string property_name;  ///< Optional ActiveType computed property name
};

struct ShardAggRequest {
    std::string prefix;
    std::string start_key;
    uint32_t principal_id = l3kv::INTERNAL_UID;
    std::shared_ptr<const CompiledShardPredicate> predicate;
    std::string group_by_path;  ///< Dotted Lite3 field path (empty = single global group "")
    std::vector<AggMetricSpec> metrics;
    lite3cpp::BufferView ctx{};
    bool parallel = true;
    std::shared_ptr<const dendron::ActiveType> active_type;  ///< Optional ActiveType for computed property evaluation
    std::string group_by_property;  ///< Optional ActiveType computed property name for grouping
};

struct AggMetricValue {
    uint64_t count = 0;
    double sum = 0.0;
    double min_val = std::numeric_limits<double>::infinity();
    double max_val = -std::numeric_limits<double>::infinity();
    bool has_value = false;

    [[nodiscard]] double value(AggKind kind) const noexcept {
        switch (kind) {
            case AggKind::Count: return static_cast<double>(count);
            case AggKind::Sum:   return sum;
            case AggKind::Avg:   return count > 0 ? (sum / static_cast<double>(count)) : 0.0;
            case AggKind::Min:   return has_value ? min_val : 0.0;
            case AggKind::Max:   return has_value ? max_val : 0.0;
        }
        return 0.0;
    }

    void add_sample(double v) noexcept {
        ++count;
        sum += v;
        if (!has_value) {
            min_val = v;
            max_val = v;
            has_value = true;
        } else {
            if (v < min_val) min_val = v;
            if (v > max_val) max_val = v;
        }
    }

    void merge_from(const AggMetricValue& other) noexcept {
        if (other.count == 0 && !other.has_value) return;
        count += other.count;
        sum += other.sum;
        if (other.has_value) {
            if (!has_value) {
                min_val = other.min_val;
                max_val = other.max_val;
                has_value = true;
            } else {
                if (other.min_val < min_val) min_val = other.min_val;
                if (other.max_val > max_val) max_val = other.max_val;
            }
        }
    }
};

struct ShardAggResult {
    /// group_key -> (metric_name -> aggregated double value)
    std::map<std::string, std::map<std::string, double>> groups;
    /// group_key -> (metric_name -> partial accumulator `{count, sum, min, max, has_value}`)
    std::map<std::string, std::map<std::string, AggMetricValue>> partial_groups;
    uint64_t records_scanned = 0;
    uint64_t records_matched = 0;
    uint64_t shards_visited = 0;

    /// Packs `{records_scanned, records_matched, shards_visited, groups: ...}` into a binary Lite3 buffer.
    /// When `partial == false` (default), emits finalized scalar doubles per metric.
    /// When `partial == true`, emits `{partial: true}` and `{count, sum, min, max, has_value}` per
    /// metric so a federated coordinator can losslessly merge `COUNT`/`SUM`/`AVG`/`MIN`/`MAX` across peers.
    [[nodiscard]] lite3cpp::Buffer to_lite3_buffer(bool partial = false) const;

    /// Merges multiple `partial == true` Lite3 wire buffers into a finalized `ShardAggResult`.
    [[nodiscard]] static bool merge_partial_buffers(
        std::span<const lite3cpp::BufferView> partials,
        const std::vector<AggMetricSpec>& metrics,
        ShardAggResult& out);
};

struct CompiledAstCacheStats {
    uint64_t hits = 0;
    uint64_t misses = 0;
    size_t predicate_entries = 0;
    size_t lens_entries = 0;
};

/// Bounded, thread-safe compiled AST cache keyed by `(is_binary, schema_fingerprint, payload_bytes)`.
[[nodiscard]] dendron::Result<std::shared_ptr<const CompiledShardPredicate>>
compile_shard_predicate_cached(std::span<const uint8_t> ast_bytes, bool is_binary_lite3);

[[nodiscard]] dendron::Result<std::shared_ptr<const dendron::CompiledLens>>
compile_lens_cached(std::span<const uint8_t> ast_bytes, bool is_binary_lite3);

[[nodiscard]] CompiledAstCacheStats compiled_ast_cache_stats() noexcept;
void clear_compiled_ast_cache() noexcept;

/// Executes a mobile binary Lite3 PUSHDOWN envelope (scan+filter+lens OR grouped aggregation)
/// against `engine`, returning the binary Lite3 response buffer.
[[nodiscard]] lite3cpp::Buffer execute_wire_pushdown(
    Engine& engine,
    lite3cpp::BufferView request_envelope,
    uint32_t principal_id = l3kv::INTERNAL_UID);

/// Executes a binary Lite3 ACTIVE_CALL envelope (`op`: `"invoke"` | `"put"` | `"create"`)
/// against `engine`, unpacking any self-carrying `ActiveEnvelope` into `engine.active_type_registry()`,
/// returning the resulting object's binary Lite3 buffer on success or
/// `{"error": "...", "check_name": "...", "detail": "..."}` on failure.
[[nodiscard]] lite3cpp::Buffer execute_wire_active_call(
    Engine& engine,
    lite3cpp::BufferView request_envelope,
    uint32_t principal_id = l3kv::INTERNAL_UID);

}  // namespace l3kvg
