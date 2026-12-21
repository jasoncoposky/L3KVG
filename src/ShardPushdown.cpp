#include "L3KVG/ShardPushdown.hpp"
#include "L3KVG/Engine.hpp"

#include "dendron/codec_lite3.hpp"
#include "dendron/dialects.hpp"
#include "dendron/pass.hpp"

#include "engine/store.hpp"
#include "exception.hpp"
#include "node.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <future>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace l3kvg {

namespace {

using namespace dendron;
using namespace lite3cpp::literals;

struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
        return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};

struct CompiledFieldPath {
    std::vector<std::string> segments;
    std::vector<lite3cpp::HashedKey> hks;

    static CompiledFieldPath parse(std::string_view path) {
        CompiledFieldPath out;
        if (path.empty()) return out;
        std::string_view rem = path;
        while (!rem.empty()) {
            const size_t dot = rem.find('.');
            if (dot == std::string_view::npos) {
                out.segments.emplace_back(rem);
                break;
            }
            if (dot > 0) {
                out.segments.emplace_back(rem.substr(0, dot));
            }
            rem.remove_prefix(dot + 1);
        }
        out.hks.reserve(out.segments.size());
        for (const auto& s : out.segments) {
            out.hks.emplace_back(s);
        }
        return out;
    }

    [[nodiscard]] bool empty() const noexcept { return hks.empty(); }

    /// Resolves all parent object segments on `view`, returning parent offset if valid.
    [[nodiscard]] bool resolve_parent(lite3cpp::BufferView view, size_t& parent_ofs) const noexcept {
        if (hks.empty() || view.size() < lite3cpp::config::node_size) {
            return false;
        }
        const auto* root_packed =
            reinterpret_cast<const lite3cpp::PackedNodeLayout*>(view.data());
        if (lite3cpp::NodeView(root_packed).type() != lite3cpp::Type::Object) {
            return false;
        }
        size_t ofs = 0;
        for (size_t i = 0; i + 1 < hks.size(); ++i) {
            auto next = view.try_get_obj(ofs, hks[i]);
            if (!next.has_value()) {
                return false;
            }
            ofs = *next;
        }
        parent_ofs = ofs;
        return true;
    }

    /// Reads numeric field (Int64 or Float64) zero-copy as double via single-probe lookup.
    [[nodiscard]] bool read_numeric(lite3cpp::BufferView view, double& out_val) const noexcept {
        size_t parent_ofs = 0;
        if (!resolve_parent(view, parent_ofs)) return false;
        const auto val = view.try_get_value(parent_ofs, hks.back());
        if (val.type == lite3cpp::Type::Int64) {
            out_val = static_cast<double>(val.scalar.i64);
            return true;
        }
        if (val.type == lite3cpp::Type::Float64) {
            out_val = val.scalar.f64;
            return true;
        }
        return false;
    }

    /// Reads group key as std::string_view via single-probe lookup (using `scratch` only for non-string formatting).
    [[nodiscard]] std::string_view read_group_key(lite3cpp::BufferView view,
                                                  std::string& scratch) const {
        if (hks.empty()) {
            return {};
        }
        size_t parent_ofs = 0;
        if (!resolve_parent(view, parent_ofs)) {
            return {};
        }
        const auto val = view.try_get_value(parent_ofs, hks.back());
        switch (val.type) {
            case lite3cpp::Type::String:
                return val.str;
            case lite3cpp::Type::Int64:
                scratch = std::to_string(val.scalar.i64);
                return scratch;
            case lite3cpp::Type::Bool:
                return val.scalar.b ? std::string_view("true") : std::string_view("false");
            case lite3cpp::Type::Float64:
                scratch = std::to_string(val.scalar.f64);
                return scratch;
            default:
                return {};
        }
    }
};

[[nodiscard]] AggKind parse_agg_kind(std::string_view s) noexcept {
    if (s == "count" || s == "COUNT") return AggKind::Count;
    if (s == "sum" || s == "SUM") return AggKind::Sum;
    if (s == "avg" || s == "AVG") return AggKind::Avg;
    if (s == "min" || s == "MIN") return AggKind::Min;
    if (s == "max" || s == "MAX") return AggKind::Max;
    return AggKind::Count;
}

[[nodiscard]] bool is_valid_lite3_object(lite3cpp::BufferView view) noexcept {
    if (view.size() < lite3cpp::config::node_size) {
        return false;
    }
    const auto* root_packed =
        reinterpret_cast<const lite3cpp::PackedNodeLayout*>(view.data());
    return lite3cpp::NodeView(root_packed).type() == lite3cpp::Type::Object;
}

[[nodiscard]] std::string_view format_dendron_group_key(const ExecResult& er,
                                                        std::string& scratch) {
    if (!er.ok()) {
        return {};
    }
    switch (er.value.type_id()) {
        case kTypeString:
            return er.value.as_string_view();
        case kTypeInt64:
            scratch = std::to_string(er.value.as_i64());
            return scratch;
        case kTypeBool:
            return er.value.as_bool() ? std::string_view("true") : std::string_view("false");
        case kTypeFloat64:
            scratch = std::to_string(er.value.as_f64());
            return scratch;
        default:
            return {};
    }
}

[[nodiscard]] std::shared_ptr<const ActiveType> resolve_active_type_spec(
    const ActiveTypeRegistry& registry,
    std::string_view type_spec) {
    if (type_spec.empty()) {
        return nullptr;
    }
    if (type_spec.find('@') != std::string_view::npos) {
        return registry.find_by_name_version(type_spec);
    }
    return registry.find_latest(type_spec);
}

[[nodiscard]] std::string_view error_code_to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok: return "ok";
        case ErrorCode::UnknownOp: return "unknown_type_or_method";
        case ErrorCode::DomainValidationFailed: return "validation_failed";
        case ErrorCode::WireDecodeError: return "wire_decode_error";
        case ErrorCode::TypeMismatch: return "type_mismatch";
        case ErrorCode::EnumConstraintViolation: return "enum_constraint_violation";
        case ErrorCode::SchemaFingerprintMismatch: return "schema_fingerprint_mismatch";
        case ErrorCode::ExecStepLimitExceeded: return "exec_step_limit_exceeded";
        case ErrorCode::ExecLoopLimitExceeded: return "exec_loop_limit_exceeded";
        case ErrorCode::MissingHandler: return "missing_handler";
        default: return "active_call_failed";
    }
}

[[nodiscard]] std::string first_diagnostic_message(const std::vector<Diagnostic>& diags,
                                                   std::string_view fallback) {
    if (!diags.empty() && !diags.front().message.empty()) {
        return diags.front().message;
    }
    return std::string(fallback);
}

[[nodiscard]] bool active_type_has_property(const ActiveType& type,
                                            std::string_view prop_name) noexcept {
    for (const auto& [pname, _] : type.flattened_def().properties) {
        if (pname == prop_name) {
            return true;
        }
    }
    return false;
}

}  // namespace

// ============================================================================
// CompiledShardPredicate
// ============================================================================

Result<std::shared_ptr<const CompiledShardPredicate>> CompiledShardPredicate::compile(
    const AstModule& raw_ast,
    std::shared_ptr<const Schema> schema,
    ExecLimits limits,
    const ActiveType* active_type) {
    try {
        if (!schema) {
            if (active_type != nullptr) {
                schema = active_type->schema() ? active_type->schema() : default_active_schema();
            } else {
                schema = default_lens_schema();
            }
        } else if (active_type != nullptr) {
            if (!active_type->schema() ||
                schema->fingerprint() != active_type->schema()->fingerprint()) {
                return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
                    Severity::Error,
                    ErrorCode::SchemaFingerprintMismatch,
                    "Shard predicate schema fingerprint does not match ActiveType schema fingerprint",
                    kInvalidNode,
                    {},
                });
            }
        }

        if (raw_ast.schema_fingerprint != 0 &&
            raw_ast.schema_fingerprint != schema->fingerprint()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
                Severity::Error,
                ErrorCode::SchemaFingerprintMismatch,
                "Shard predicate AST schema_fingerprint mismatch",
                kInvalidNode,
                {},
            });
        }

        const AstModule* ast_for_pm = &raw_ast;
        AstModule inlined_ast;
        if (active_type != nullptr) {
            std::unordered_map<std::string, std::shared_ptr<const AstModule>> prop_map;
            const auto& flat_props = active_type->flattened_def().properties;
            prop_map.reserve(flat_props.size());
            for (const auto& [pname, past] : flat_props) {
                prop_map[pname] = past;
            }
            auto inlined_res = inline_active_properties(raw_ast, *schema, prop_map);
            if (!inlined_res.ok()) {
                return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                    inlined_res.diagnostics());
            }
            inlined_ast = std::move(inlined_res.value());
            ast_for_pm = &inlined_ast;
        }

        PassManager pm;
        pm.add_transform(&constant_fold);
        pm.add_transform(&normalize_in_sets);
        pm.enable_bind_locals(true);
        auto mod_res = pm.run(*ast_for_pm, *schema);
        if (!mod_res.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                mod_res.diagnostics());
        }
        auto mod = std::move(mod_res.value());

        if (mod->roots.empty()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
                Severity::Error,
                ErrorCode::InvalidNodeId,
                "Shard predicate AST has no root node",
                kInvalidNode,
                {},
            });
        }

        NodeView root_nv(mod.get(), mod->roots[0]);
        if (!root_nv.valid() || root_nv.category() != NodeCategory::Expr) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
                Severity::Error,
                ErrorCode::DomainValidationFailed,
                "Shard predicate root must be a pure Expr node",
                mod->roots[0],
                {},
            });
        }

        auto engine = std::make_shared<ExecutionEngine>(*schema);
        bind_lite3_active_handlers(*engine, *schema);

        auto prog_res = compile_bytecode(mod, mod->roots[0], *schema, *engine);
        if (!prog_res.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                prog_res.diagnostics());
        }

        std::shared_ptr<const CompiledShardPredicate> pred(new CompiledShardPredicate(
            std::move(schema),
            std::move(engine),
            std::move(mod),
            std::move(prog_res.value()),
            limits));
        return Result<std::shared_ptr<const CompiledShardPredicate>>::success(std::move(pred));
    } catch (const lite3cpp::exception& e) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, e.what(), kInvalidNode, {}});
    } catch (const std::exception& e) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, e.what(), kInvalidNode, {}});
    } catch (...) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, "Unknown exception compiling shard predicate",
            kInvalidNode, {}});
    }
}

Result<std::shared_ptr<const CompiledShardPredicate>> CompiledShardPredicate::compile_json(
    std::string_view json,
    std::shared_ptr<const Schema> schema,
    ExecLimits limits,
    const ActiveType* active_type) {
    try {
        if (!schema) {
            if (active_type != nullptr) {
                schema = active_type->schema() ? active_type->schema() : default_active_schema();
            } else {
                schema = default_lens_schema();
            }
        } else if (active_type != nullptr) {
            if (!active_type->schema() ||
                schema->fingerprint() != active_type->schema()->fingerprint()) {
                return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
                    Severity::Error,
                    ErrorCode::SchemaFingerprintMismatch,
                    "Shard predicate schema fingerprint does not match ActiveType schema fingerprint",
                    kInvalidNode,
                    {},
                });
            }
        }
        auto dec = decode_json(json, *schema);
        if (!dec.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                dec.diagnostics());
        }
        return compile(dec.value(), std::move(schema), limits, active_type);
    } catch (const std::exception& e) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, e.what(), kInvalidNode, {}});
    } catch (...) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, "Unknown exception decoding predicate JSON",
            kInvalidNode, {}});
    }
}

Result<std::shared_ptr<const CompiledShardPredicate>> CompiledShardPredicate::compile_lite3(
    const lite3cpp::Buffer& buf,
    std::shared_ptr<const Schema> schema,
    ExecLimits limits,
    const ActiveType* active_type) {
    try {
        if (!schema) {
            if (active_type != nullptr) {
                schema = active_type->schema() ? active_type->schema() : default_active_schema();
            } else {
                schema = default_lens_schema();
            }
        } else if (active_type != nullptr) {
            if (!active_type->schema() ||
                schema->fingerprint() != active_type->schema()->fingerprint()) {
                return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
                    Severity::Error,
                    ErrorCode::SchemaFingerprintMismatch,
                    "Shard predicate schema fingerprint does not match ActiveType schema fingerprint",
                    kInvalidNode,
                    {},
                });
            }
        }
        auto dec = decode_lite3(buf, *schema);
        if (!dec.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                dec.diagnostics());
        }
        return compile(dec.value(), std::move(schema), limits, active_type);
    } catch (const std::exception& e) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, e.what(), kInvalidNode, {}});
    } catch (...) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(Diagnostic{
            Severity::Error, ErrorCode::WireDecodeError, "Unknown exception decoding predicate Lite3",
            kInvalidNode, {}});
    }
}

bool CompiledShardPredicate::matches(lite3cpp::BufferView record_view,
                                     EvalFrame& frame,
                                     lite3cpp::BufferView ctx) const noexcept {
    if (!program_ || !engine_ || record_view.size() < lite3cpp::config::node_size) {
        return false;
    }
    try {
        LensContext lctx;
        lctx.in = record_view;
        lctx.out = nullptr;
        lctx.ctx = ctx;

        ActiveContext actx{record_view, record_view};

        HostContext host;
        host.set(kLensContextHostSlot, &lctx);
        host.set(kActiveContextHostSlot, &actx);

        ExecResult r = BytecodeVM::run(*program_, frame, host, limits_);
        if (!r.ok()) {
            return false;
        }
        if (r.value.type_id() == kTypeBool) {
            return r.value.as_bool();
        }
        if (r.value.type_id() == kTypeInt64) {
            return r.value.as_i64() != 0;
        }
        return false;
    } catch (...) {
        return false;
    }
}

bool CompiledShardPredicate::matches(lite3cpp::BufferView record_view,
                                     lite3cpp::BufferView ctx) const noexcept {
    EvalFrame frame;
    return matches(record_view, frame, ctx);
}

// ============================================================================
// Wire Serialization
// ============================================================================

lite3cpp::Buffer ShardScanResult::to_lite3_buffer() const {
    lite3cpp::Buffer out(rows.size() * 128 + 256);
    out.init_object();
    out.set_i64(0, "records_scanned"_hk, static_cast<int64_t>(records_scanned));
    out.set_i64(0, "records_matched"_hk, static_cast<int64_t>(records_matched));
    out.set_i64(0, "shards_visited"_hk, static_cast<int64_t>(shards_visited));
    size_t arr = out.set_arr(0, "rows"_hk);
    for (const auto& [k, val] : rows) {
        size_t item = out.arr_append_obj(arr);
        out.set_str(item, "key"_hk, k);
        out.set_bytes(item, "value"_hk, std::as_bytes(std::span(val.data(), val.size())));
    }
    return out;
}

lite3cpp::Buffer ShardAggResult::to_lite3_buffer(bool partial) const {
    lite3cpp::Buffer out(groups.size() * (partial ? 256 : 128) + 256);
    out.init_object();
    out.set_i64(0, "records_scanned"_hk, static_cast<int64_t>(records_scanned));
    out.set_i64(0, "records_matched"_hk, static_cast<int64_t>(records_matched));
    out.set_i64(0, "shards_visited"_hk, static_cast<int64_t>(shards_visited));
    if (partial) {
        out.set_bool(0, "partial"_hk, true);
        size_t g_ofs = out.set_obj(0, "groups"_hk);
        for (const auto& [gkey, metrics] : partial_groups) {
            const lite3cpp::HashedKey ghk(gkey);
            size_t m_ofs = out.set_obj(g_ofs, ghk);
            for (const auto& [mname, acc] : metrics) {
                size_t a_ofs = out.set_obj(m_ofs, lite3cpp::HashedKey(mname));
                out.set_i64(a_ofs, "count"_hk, static_cast<int64_t>(acc.count));
                out.set_f64(a_ofs, "sum"_hk, acc.sum);
                out.set_f64(a_ofs, "min"_hk, acc.has_value ? acc.min_val : 0.0);
                out.set_f64(a_ofs, "max"_hk, acc.has_value ? acc.max_val : 0.0);
                out.set_bool(a_ofs, "has_value"_hk, acc.has_value);
            }
        }
        return out;
    }

    size_t g_ofs = out.set_obj(0, "groups"_hk);
    for (const auto& [gkey, metrics] : groups) {
        const lite3cpp::HashedKey ghk(gkey);
        size_t m_ofs = out.set_obj(g_ofs, ghk);
        for (const auto& [mname, mval] : metrics) {
            out.set_f64(m_ofs, lite3cpp::HashedKey(mname), mval);
        }
    }
    return out;
}

bool ShardAggResult::merge_partial_buffers(
    std::span<const lite3cpp::BufferView> partials,
    const std::vector<AggMetricSpec>& metrics,
    ShardAggResult& out) {
    out = ShardAggResult{};
    for (const auto& pv : partials) {
        if (pv.size() < lite3cpp::config::node_size) {
            return false;
        }
        if (!pv.try_get_bool(0, "partial"_hk).value_or(false)) {
            return false;
        }
        out.records_scanned += static_cast<uint64_t>(pv.try_get_i64(0, "records_scanned"_hk).value_or(0));
        out.records_matched += static_cast<uint64_t>(pv.try_get_i64(0, "records_matched"_hk).value_or(0));
        out.shards_visited += static_cast<uint64_t>(pv.try_get_i64(0, "shards_visited"_hk).value_or(0));

        auto g_ofs = pv.try_get_obj(0, "groups"_hk);
        if (!g_ofs.has_value()) {
            continue;
        }
        for (auto git = pv.begin(*g_ofs); git != pv.end(*g_ofs); ++git) {
            const auto entry = *git;
            const std::string gkey(entry.key);
            auto m_ofs = pv.try_get_obj(*g_ofs, lite3cpp::HashedKey(gkey));
            if (!m_ofs.has_value()) {
                continue;
            }
            auto& dst_group = out.partial_groups[gkey];
            for (const auto& spec : metrics) {
                auto a_ofs = pv.try_get_obj(*m_ofs, lite3cpp::HashedKey(spec.name));
                if (!a_ofs.has_value()) {
                    continue;
                }
                AggMetricValue acc;
                acc.count = static_cast<uint64_t>(pv.try_get_i64(*a_ofs, "count"_hk).value_or(0));
                acc.sum = pv.try_get_f64(*a_ofs, "sum"_hk).value_or(0.0);
                acc.min_val = pv.try_get_f64(*a_ofs, "min"_hk).value_or(0.0);
                acc.max_val = pv.try_get_f64(*a_ofs, "max"_hk).value_or(0.0);
                acc.has_value = pv.try_get_bool(*a_ofs, "has_value"_hk).value_or(false);
                dst_group[spec.name].merge_from(acc);
            }
        }
    }

    for (const auto& [gkey, pmetrics] : out.partial_groups) {
        auto& dst = out.groups[gkey];
        for (const auto& spec : metrics) {
            auto it = pmetrics.find(spec.name);
            if (it != pmetrics.end()) {
                dst[spec.name] = it->second.value(spec.kind);
            } else {
                dst[spec.name] = 0.0;
            }
        }
    }
    return true;
}

// ============================================================================
// Engine::pushdown_scan & Engine::pushdown_aggregate
// ============================================================================

ShardScanResult Engine::pushdown_scan(const ShardScanRequest& req) {
    ShardScanResult result;
    if (!store_ || req.limit == 0) {
        return result;
    }

    struct LocalScan {
        std::vector<std::pair<std::string, lite3cpp::Buffer>> rows;
        uint64_t scanned = 0;
        uint64_t matched = 0;
    };

    auto run_shard = [&](size_t shard_idx) -> LocalScan {
        LocalScan local;
        EvalFrame frame;
        lite3cpp::Buffer proj_scratch(256);
        store_->visit_shard_prefix_views(
            shard_idx, req.prefix, req.start_key, req.principal_id,
            [&](std::string_view key, lite3cpp::BufferView view) -> bool {
                ++local.scanned;
                if (req.predicate && !req.predicate->matches(view, frame, req.ctx)) {
                    return true;
                }
                ++local.matched;
                if (req.projection_lens) {
                    ExecResult lr = req.projection_lens->apply(view, proj_scratch, frame, req.ctx);
                    if (!lr.ok()) {
                        return true;
                    }
                    std::vector<uint8_t> owned(
                        proj_scratch.data(), proj_scratch.data() + proj_scratch.size());
                    local.rows.emplace_back(std::string(key), lite3cpp::Buffer(std::move(owned)));
                } else {
                    std::vector<uint8_t> owned(view.data(), view.data() + view.size());
                    local.rows.emplace_back(std::string(key), lite3cpp::Buffer(std::move(owned)));
                }
                return local.rows.size() < req.limit;
            });
        return local;
    };

    if (auto single = store_->routing_shard_for_prefix(req.prefix)) {
        LocalScan local = run_shard(*single);
        result.rows = std::move(local.rows);
        result.records_scanned = local.scanned;
        result.records_matched = local.matched;
        result.shards_visited = 1;
        return result;
    }

    constexpr size_t kShards = l3kv::Engine::shard_count();
    result.shards_visited = kShards;

    std::array<LocalScan, kShards> per_shard;
    if (req.parallel && pool_) {
        std::array<std::future<LocalScan>, kShards> futs;
        for (size_t i = 0; i < kShards; ++i) {
            futs[i] = pool_->enqueue([&run_shard, i]() { return run_shard(i); });
        }
        for (size_t i = 0; i < kShards; ++i) {
            per_shard[i] = futs[i].get();
        }
    } else {
        for (size_t i = 0; i < kShards; ++i) {
            per_shard[i] = run_shard(i);
        }
    }

    size_t total_rows = 0;
    for (size_t i = 0; i < kShards; ++i) {
        result.records_scanned += per_shard[i].scanned;
        result.records_matched += per_shard[i].matched;
        total_rows += per_shard[i].rows.size();
    }
    result.rows.reserve(total_rows);
    for (size_t i = 0; i < kShards; ++i) {
        for (auto& kv : per_shard[i].rows) {
            result.rows.push_back(std::move(kv));
        }
    }
    std::sort(result.rows.begin(), result.rows.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    if (result.rows.size() > req.limit) {
        result.rows.resize(req.limit);
    }
    return result;
}

ShardAggResult Engine::pushdown_aggregate(const ShardAggRequest& req) {
    ShardAggResult result;
    if (!store_) {
        return result;
    }

    bool needs_active_type = !req.group_by_property.empty();
    if (!needs_active_type) {
        for (const auto& m : req.metrics) {
            if (!m.property_name.empty()) {
                needs_active_type = true;
                break;
            }
        }
    }
    if (needs_active_type && !req.active_type) {
        return result;
    }
    if (needs_active_type) {
        if (!req.group_by_property.empty() &&
            !active_type_has_property(*req.active_type, req.group_by_property)) {
            return result;
        }
        for (const auto& m : req.metrics) {
            if (!m.property_name.empty() &&
                !active_type_has_property(*req.active_type, m.property_name)) {
                return result;
            }
        }
    }

    const CompiledFieldPath group_path = CompiledFieldPath::parse(req.group_by_path);
    std::vector<CompiledFieldPath> metric_paths;
    metric_paths.reserve(req.metrics.size());
    for (const auto& m : req.metrics) {
        metric_paths.push_back(CompiledFieldPath::parse(m.value_path));
    }

    using GroupMap = std::unordered_map<std::string,
                                        std::vector<AggMetricValue>,
                                        TransparentStringHash,
                                        std::equal_to<>>;

    struct LocalAgg {
        GroupMap groups;
        uint64_t scanned = 0;
        uint64_t matched = 0;
    };

    const size_t n_metrics = req.metrics.size();
    const bool use_prop_group_by = !req.group_by_property.empty();
    const bool has_group_by = use_prop_group_by || !group_path.empty();

    auto run_shard = [&](size_t shard_idx) -> LocalAgg {
        LocalAgg local;
        EvalFrame frame;
        std::string g_scratch;
        std::vector<AggMetricValue> global_acc(n_metrics);

        store_->visit_shard_prefix_views(
            shard_idx, req.prefix, req.start_key, req.principal_id,
            [&](std::string_view /*key*/, lite3cpp::BufferView view) -> bool {
                ++local.scanned;
                if (req.predicate && !req.predicate->matches(view, frame, req.ctx)) {
                    return true;
                }
                ++local.matched;

                std::vector<AggMetricValue>* target_acc = nullptr;
                if (!has_group_by) {
                    target_acc = &global_acc;
                } else {
                    ExecResult group_er;
                    std::string_view gk;
                    if (use_prop_group_by) {
                        group_er = req.active_type->eval_property(
                            view, req.group_by_property, frame, req.ctx);
                        gk = format_dendron_group_key(group_er, g_scratch);
                    } else {
                        gk = group_path.read_group_key(view, g_scratch);
                    }
                    auto it = local.groups.find(gk);
                    if (it == local.groups.end()) {
                        it = local.groups
                                 .emplace(std::string(gk), std::vector<AggMetricValue>(n_metrics))
                                 .first;
                    }
                    target_acc = &it->second;
                }

                for (size_t mi = 0; mi < n_metrics; ++mi) {
                    const auto& spec = req.metrics[mi];
                    auto& acc = (*target_acc)[mi];
                    if (!spec.property_name.empty()) {
                        const ExecResult pr = req.active_type->eval_property(
                            view, spec.property_name, frame, req.ctx);
                        if (pr.ok()) {
                            if (pr.value.type_id() == kTypeInt64) {
                                acc.add_sample(static_cast<double>(pr.value.as_i64()));
                            } else if (pr.value.type_id() == kTypeFloat64) {
                                acc.add_sample(pr.value.as_f64());
                            } else if (spec.kind == AggKind::Count && !pr.value.is_null()) {
                                ++acc.count;
                                acc.has_value = true;
                            }
                        }
                    } else if (spec.kind == AggKind::Count && metric_paths[mi].empty()) {
                        ++acc.count;
                        acc.has_value = true;
                    } else {
                        double v = 0.0;
                        if (metric_paths[mi].read_numeric(view, v)) {
                            acc.add_sample(v);
                        }
                    }
                }
                return true;
            });

        if (!has_group_by && local.matched > 0) {
            local.groups.emplace(std::string{}, std::move(global_acc));
        }
        return local;
    };

    constexpr size_t kShards = l3kv::Engine::shard_count();
    std::vector<LocalAgg> shard_results;

    if (auto single = store_->routing_shard_for_prefix(req.prefix)) {
        result.shards_visited = 1;
        shard_results.push_back(run_shard(*single));
    } else {
        result.shards_visited = kShards;
        shard_results.resize(kShards);
        if (req.parallel && pool_) {
            std::array<std::future<LocalAgg>, kShards> futs;
            for (size_t i = 0; i < kShards; ++i) {
                futs[i] = pool_->enqueue([&run_shard, i]() { return run_shard(i); });
            }
            for (size_t i = 0; i < kShards; ++i) {
                shard_results[i] = futs[i].get();
            }
        } else {
            for (size_t i = 0; i < kShards; ++i) {
                shard_results[i] = run_shard(i);
            }
        }
    }

    // Merge tiny per-shard accumulators
    std::map<std::string, std::vector<AggMetricValue>> merged;
    for (auto& sr : shard_results) {
        result.records_scanned += sr.scanned;
        result.records_matched += sr.matched;
        for (const auto& [gkey, accs] : sr.groups) {
            auto& dst = merged[gkey];
            if (dst.size() < n_metrics) {
                dst.resize(n_metrics);
            }
            for (size_t mi = 0; mi < n_metrics; ++mi) {
                dst[mi].merge_from(accs[mi]);
            }
        }
    }

    for (const auto& [gkey, accs] : merged) {
        auto& out_metrics = result.groups[gkey];
        auto& out_partial = result.partial_groups[gkey];
        for (size_t mi = 0; mi < n_metrics; ++mi) {
            out_metrics[req.metrics[mi].name] = accs[mi].value(req.metrics[mi].kind);
            out_partial[req.metrics[mi].name] = accs[mi];
        }
    }
    return result;
}

// ============================================================================
// Bounded Compiled AST Cache (shared by PUSHDOWN and TRANSFORM RPCs)
// ============================================================================

namespace {

constexpr size_t kMaxCachedAstEntries = 256;

struct AstCacheState {
    std::shared_mutex mu;
    std::unordered_map<std::string, std::shared_ptr<const CompiledShardPredicate>> predicates;
    std::unordered_map<std::string, std::shared_ptr<const CompiledLens>> lenses;
    std::atomic<uint64_t> hits{0};
    std::atomic<uint64_t> misses{0};
};

AstCacheState& ast_cache() {
    static AstCacheState state;
    return state;
}

std::string make_ast_cache_key(std::span<const uint8_t> bytes, bool is_binary, uint64_t schema_fp) {
    std::string key;
    key.reserve(1 + sizeof(uint64_t) + bytes.size());
    key.push_back(is_binary ? '\x01' : '\x00');
    const char* fp_bytes = reinterpret_cast<const char*>(&schema_fp);
    key.append(fp_bytes, sizeof(uint64_t));
    if (!bytes.empty()) {
        key.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    return key;
}

}  // namespace

Result<std::shared_ptr<const CompiledShardPredicate>> compile_shard_predicate_cached(
    std::span<const uint8_t> ast_bytes,
    bool is_binary_lite3) {
    auto schema = default_lens_schema();
    const std::string key = make_ast_cache_key(ast_bytes, is_binary_lite3, schema->fingerprint());
    auto& cache = ast_cache();

    {
        std::shared_lock<std::shared_mutex> lk(cache.mu);
        if (auto it = cache.predicates.find(key); it != cache.predicates.end()) {
            cache.hits.fetch_add(1, std::memory_order_relaxed);
            return Result<std::shared_ptr<const CompiledShardPredicate>>::success(it->second);
        }
    }

    cache.misses.fetch_add(1, std::memory_order_relaxed);
    auto compiled = is_binary_lite3
                        ? CompiledShardPredicate::compile_lite3(
                              lite3cpp::Buffer::from_view(ast_bytes.data(), ast_bytes.size()),
                              schema)
                        : CompiledShardPredicate::compile_json(
                              std::string_view(reinterpret_cast<const char*>(ast_bytes.data()),
                                               ast_bytes.size()),
                              schema);
    if (!compiled.ok()) {
        return compiled;
    }

    {
        std::unique_lock<std::shared_mutex> lk(cache.mu);
        if (cache.predicates.size() >= kMaxCachedAstEntries) {
            cache.predicates.clear();
        }
        cache.predicates.emplace(key, compiled.value());
    }
    return compiled;
}

Result<std::shared_ptr<const CompiledLens>> compile_lens_cached(
    std::span<const uint8_t> ast_bytes,
    bool is_binary_lite3) {
    auto schema = default_lens_schema();
    const std::string key = make_ast_cache_key(ast_bytes, is_binary_lite3, schema->fingerprint());
    auto& cache = ast_cache();

    {
        std::shared_lock<std::shared_mutex> lk(cache.mu);
        if (auto it = cache.lenses.find(key); it != cache.lenses.end()) {
            cache.hits.fetch_add(1, std::memory_order_relaxed);
            return Result<std::shared_ptr<const CompiledLens>>::success(it->second);
        }
    }

    cache.misses.fetch_add(1, std::memory_order_relaxed);
    auto compiled = is_binary_lite3
                        ? CompiledLens::compile_lite3(
                              lite3cpp::Buffer::from_view(ast_bytes.data(), ast_bytes.size()),
                              schema)
                        : CompiledLens::compile_json(
                              std::string_view(reinterpret_cast<const char*>(ast_bytes.data()),
                                               ast_bytes.size()),
                              schema);
    if (!compiled.ok()) {
        return compiled;
    }

    {
        std::unique_lock<std::shared_mutex> lk(cache.mu);
        if (cache.lenses.size() >= kMaxCachedAstEntries) {
            cache.lenses.clear();
        }
        cache.lenses.emplace(key, compiled.value());
    }
    return compiled;
}

CompiledAstCacheStats compiled_ast_cache_stats() noexcept {
    auto& cache = ast_cache();
    std::shared_lock<std::shared_mutex> lk(cache.mu);
    CompiledAstCacheStats st;
    st.hits = cache.hits.load(std::memory_order_relaxed);
    st.misses = cache.misses.load(std::memory_order_relaxed);
    st.predicate_entries = cache.predicates.size();
    st.lens_entries = cache.lenses.size();
    return st;
}

void clear_compiled_ast_cache() noexcept {
    auto& cache = ast_cache();
    std::unique_lock<std::shared_mutex> lk(cache.mu);
    cache.predicates.clear();
    cache.lenses.clear();
    cache.hits.store(0, std::memory_order_relaxed);
    cache.misses.store(0, std::memory_order_relaxed);
}

// ============================================================================
// Wire Mobile-Compute Pushdown Envelope Executor
// ============================================================================

lite3cpp::Buffer execute_wire_pushdown(Engine& engine,
                                       lite3cpp::BufferView req_env,
                                       uint32_t principal_id) {
    lite3cpp::Buffer err_buf(128);
    auto make_err = [&](std::string_view msg) {
        err_buf.clear();
        err_buf.init_object();
        err_buf.set_str(0, "error"_hk, msg);
        return err_buf;
    };

    if (!is_valid_lite3_object(req_env)) {
        return make_err("invalid_pushdown_envelope");
    }

    const std::string_view mode = req_env.try_get_str(0, "mode"_hk).value_or("scan");
    const std::string_view prefix = req_env.try_get_str(0, "prefix"_hk).value_or("");
    const std::string_view start_key = req_env.try_get_str(0, "start_key"_hk).value_or("");

    // Optional ActiveType resolution for computed-property predicates and aggregations
    std::shared_ptr<const ActiveType> active_type;
    if (req_env.get_type_noexcept(0, "type"_hk) != lite3cpp::Type::Invalid) {
        auto type_sv = req_env.try_get_str(0, "type"_hk);
        if (!type_sv.has_value() || type_sv->empty()) {
            return make_err("invalid_active_type");
        }
        active_type = resolve_active_type_spec(engine.active_type_registry(), *type_sv);
        if (!active_type) {
            return make_err("unknown_active_type");
        }
    }

    // Compile optional predicate (binary Lite3 or JSON string)
    std::shared_ptr<const CompiledShardPredicate> pred;
    const auto pval = req_env.try_get_value(0, "predicate_ast"_hk);
    if (pval.type == lite3cpp::Type::Bytes) {
        auto res = active_type
                       ? CompiledShardPredicate::compile_lite3(
                             lite3cpp::Buffer::from_view(
                                 reinterpret_cast<const uint8_t*>(pval.bytes.data()),
                                 pval.bytes.size()),
                             nullptr, {}, active_type.get())
                       : compile_shard_predicate_cached(
                             std::span<const uint8_t>(
                                 reinterpret_cast<const uint8_t*>(pval.bytes.data()),
                                 pval.bytes.size()),
                             /*is_binary_lite3=*/true);
        if (!res.ok()) return make_err("predicate_compile_failed");
        pred = std::move(res.value());
    } else if (pval.type == lite3cpp::Type::String) {
        auto res = active_type
                       ? CompiledShardPredicate::compile_json(
                             pval.str, nullptr, {}, active_type.get())
                       : compile_shard_predicate_cached(
                             std::span<const uint8_t>(
                                 reinterpret_cast<const uint8_t*>(pval.str.data()),
                                 pval.str.size()),
                             /*is_binary_lite3=*/false);
        if (!res.ok()) return make_err("predicate_compile_failed");
        pred = std::move(res.value());
    }

    // Optional caller ctx buffer
    lite3cpp::BufferView ctx_view{};
    if (auto cbytes = req_env.try_get_bytes(0, "ctx"_hk)) {
        ctx_view = lite3cpp::BufferView(
            reinterpret_cast<const uint8_t*>(cbytes->data()), cbytes->size());
    }

    if (mode == "aggregate") {
        ShardAggRequest areq;
        areq.prefix.assign(prefix);
        areq.start_key.assign(start_key);
        areq.principal_id = principal_id;
        areq.predicate = std::move(pred);
        areq.group_by_path.assign(req_env.try_get_str(0, "group_by"_hk).value_or(""));
        areq.active_type = active_type ? active_type : engine.resolve_active_type(prefix);
        areq.group_by_property.assign(req_env.try_get_str(0, "group_by_property"_hk).value_or(""));
        areq.ctx = ctx_view;

        bool needs_active_type = !areq.group_by_property.empty();
        if (auto marr = req_env.try_get_arr(0, "metrics"_hk)) {
            const uint32_t n = req_env.arr_size(*marr);
            areq.metrics.reserve(n);
            for (uint32_t i = 0; i < n; ++i) {
                if (auto mofs = req_env.arr_try_get_obj(*marr, i)) {
                    AggMetricSpec spec;
                    spec.name.assign(req_env.try_get_str(*mofs, "name"_hk).value_or("m"));
                    spec.kind = parse_agg_kind(req_env.try_get_str(*mofs, "kind"_hk).value_or("count"));
                    spec.value_path.assign(req_env.try_get_str(*mofs, "path"_hk).value_or(""));
                    spec.property_name.assign(req_env.try_get_str(*mofs, "property"_hk).value_or(""));
                    if (!spec.property_name.empty()) {
                        needs_active_type = true;
                    }
                    areq.metrics.push_back(std::move(spec));
                }
            }
        }
        if (needs_active_type && !areq.active_type) {
            return make_err("missing_active_type");
        }
        if (needs_active_type) {
            if (!areq.group_by_property.empty() &&
                !active_type_has_property(*areq.active_type, areq.group_by_property)) {
                return make_err("unknown_active_property");
            }
            for (const auto& spec : areq.metrics) {
                if (!spec.property_name.empty() &&
                    !active_type_has_property(*areq.active_type, spec.property_name)) {
                    return make_err("unknown_active_property");
                }
            }
        }
        const bool partial = req_env.try_get_bool(0, "partial"_hk).value_or(false);
        return engine.pushdown_aggregate(areq).to_lite3_buffer(partial);
    }

    // Default: "scan" (+ optional projection lens)
    ShardScanRequest sreq;
    sreq.prefix.assign(prefix);
    sreq.start_key.assign(start_key);
    sreq.limit = static_cast<size_t>(req_env.try_get_i64(0, "limit"_hk).value_or(1000));
    sreq.principal_id = principal_id;
    sreq.predicate = std::move(pred);
    sreq.ctx = ctx_view;

    const auto lval = req_env.try_get_value(0, "lens_ast"_hk);
    if (lval.type == lite3cpp::Type::Bytes) {
        auto res = compile_lens_cached(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(lval.bytes.data()),
                                     lval.bytes.size()),
            /*is_binary_lite3=*/true);
        if (!res.ok()) return make_err("lens_compile_failed");
        sreq.projection_lens = std::move(res.value());
    } else if (lval.type == lite3cpp::Type::String) {
        auto res = compile_lens_cached(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(lval.str.data()),
                                     lval.str.size()),
            /*is_binary_lite3=*/false);
        if (!res.ok()) return make_err("lens_compile_failed");
        sreq.projection_lens = std::move(res.value());
    }

    return engine.pushdown_scan(sreq).to_lite3_buffer();
}

// ============================================================================
// Wire ACTIVE_CALL Executor (put / invoke / create + self-carrying ActiveEnvelope)
// ============================================================================

lite3cpp::Buffer execute_wire_active_call(Engine& engine,
                                          lite3cpp::BufferView req_env,
                                          uint32_t principal_id) {
    auto make_err = [](std::string_view error_code,
                       std::string_view check_name = {},
                       std::string_view detail = {}) -> lite3cpp::Buffer {
        lite3cpp::Buffer err(128 + error_code.size() + check_name.size() + detail.size());
        err.init_object();
        err.set_str(0, "error"_hk, error_code);
        err.set_str(0, "check_name"_hk, check_name);
        err.set_str(0, "detail"_hk, detail);
        return err;
    };

    try {
        if (!is_valid_lite3_object(req_env)) {
            return make_err("invalid_active_envelope", "", "request envelope is not a valid Lite3 Object");
        }

        const auto op_opt = req_env.try_get_str(0, "op"_hk);
        if (!op_opt.has_value()) {
            return make_err("invalid_op", "", "missing or non-string 'op'");
        }
        const std::string_view op = *op_opt;
        const bool is_put = (op == "put");
        const bool is_invoke = (op == "invoke");
        const bool is_create = (op == "create");
        if (!is_put && !is_invoke && !is_create) {
            return make_err("unknown_op", "", "unsupported 'op': expected 'put', 'invoke', or 'create'");
        }

        const auto key_opt = req_env.try_get_str(0, "key"_hk);
        if (!key_opt.has_value() || key_opt->empty()) {
            return make_err("missing_key", "", "missing or empty 'key'");
        }
        const std::string_view key = *key_opt;

        std::string_view method;
        if (is_invoke) {
            const auto method_opt = req_env.try_get_str(0, "method"_hk);
            if (!method_opt.has_value() || method_opt->empty()) {
                return make_err("missing_method", "", "invoke requires non-empty 'method'");
            }
            method = *method_opt;
        }

        // Validate optional ctx bytes before any side effects
        lite3cpp::BufferView ctx_view{};
        if (req_env.get_type_noexcept(0, "ctx"_hk) != lite3cpp::Type::Invalid) {
            const auto cbytes = req_env.try_get_bytes(0, "ctx"_hk);
            if (!cbytes.has_value()) {
                return make_err("invalid_ctx", "", "'ctx' must be Bytes");
            }
            if (!cbytes->empty()) {
                ctx_view = lite3cpp::BufferView(
                    reinterpret_cast<const uint8_t*>(cbytes->data()), cbytes->size());
                if (!is_valid_lite3_object(ctx_view)) {
                    return make_err("invalid_ctx", "", "'ctx' is not a valid Lite3 Object");
                }
            }
        }

        // Validate optional explicit type string shape before unpacking any envelope
        std::optional<std::string_view> explicit_type_name;
        if (req_env.get_type_noexcept(0, "type"_hk) != lite3cpp::Type::Invalid) {
            const auto tsv = req_env.try_get_str(0, "type"_hk);
            if (!tsv.has_value() || tsv->empty()) {
                return make_err("invalid_type", "", "'type' must be a non-empty string");
            }
            explicit_type_name = *tsv;
        }

        // Validate optional payload bytes shape
        bool has_explicit_payload = false;
        lite3cpp::BufferView explicit_payload_view{};
        if (req_env.get_type_noexcept(0, "payload"_hk) != lite3cpp::Type::Invalid) {
            const auto pbytes = req_env.try_get_bytes(0, "payload"_hk);
            if (!pbytes.has_value()) {
                return make_err("invalid_payload", "", "'payload' must be Bytes");
            }
            has_explicit_payload = true;
            explicit_payload_view = lite3cpp::BufferView(
                reinterpret_cast<const uint8_t*>(pbytes->data()), pbytes->size());
        }

        // Validate optional envelope bytes shape
        bool has_envelope = false;
        lite3cpp::BufferView envelope_view{};
        if (req_env.get_type_noexcept(0, "envelope"_hk) != lite3cpp::Type::Invalid) {
            const auto ebytes = req_env.try_get_bytes(0, "envelope"_hk);
            if (!ebytes.has_value()) {
                return make_err("invalid_envelope", "", "'envelope' must be Bytes");
            }
            has_envelope = true;
            envelope_view = lite3cpp::BufferView(
                reinterpret_cast<const uint8_t*>(ebytes->data()), ebytes->size());
        }

        // Check ACL before unpacking a self-carrying envelope so unauthorized callers
        // cannot register types in engine.active_type_registry().
        auto* store = engine.get_store();
        if (!store) {
            return make_err("store_unavailable", "", "backing store is unavailable");
        }
        if (principal_id != l3kv::INTERNAL_UID && principal_id != l3kv::ADMIN_UID) {
            const auto perm = store->credentials().check_permission(principal_id, key);
            const bool can_read = (perm & l3kv::Permission::READ) || (perm & l3kv::Permission::ADMIN);
            const bool can_write = (perm & l3kv::Permission::WRITE) || (perm & l3kv::Permission::ADMIN);
            if ((is_invoke && (!can_read || !can_write)) || (!is_invoke && !can_write)) {
                return make_err("unauthorized", "", "Access Denied for key " + std::string(key));
            }
        }

        // Stage self-carrying ActiveEnvelope WITHOUT mutating engine.active_type_registry() yet.
        // Fast path: read-only fingerprint cache hit with matching metadata unpacks without mutation.
        // Cold path: unpack into a temporary staging registry and validate all security/governance
        // invariants before committing unpacked.type into engine.active_type_registry().
        UnpackedEnvelope unpacked;
        bool envelope_type_needs_registration = false;
        if (has_envelope) {
            if (!is_valid_lite3_object(envelope_view)) {
                return make_err("invalid_envelope", "", "ActiveEnvelope buffer is not a valid Lite3 Object");
            }
            bool fast_hit = false;
            if (const auto fp_opt = envelope_view.try_get_i64(0, "type_fp"_hk); fp_opt.has_value()) {
                const uint64_t env_fp = static_cast<uint64_t>(*fp_opt);
                if (auto cached = engine.active_type_registry().find_by_fingerprint(env_fp)) {
                    const bool has_name =
                        envelope_view.get_type_noexcept(0, "type_name"_hk) != lite3cpp::Type::Invalid;
                    const bool has_ver =
                        envelope_view.get_type_noexcept(0, "type_version"_hk) != lite3cpp::Type::Invalid;
                    const auto name_opt = envelope_view.try_get_str(0, "type_name"_hk);
                    const auto ver_opt = envelope_view.try_get_str(0, "type_version"_hk);
                    const bool name_ok = !has_name || (name_opt.has_value() && cached->name() == *name_opt);
                    const bool ver_ok = !has_ver || (ver_opt.has_value() && cached->version() == *ver_opt);
                    if (name_ok && ver_ok) {
                        auto ur = ActiveEnvelope::unpack(
                            envelope_view, engine.active_type_registry(), unpacked);
                        if (!ur.ok()) {
                            return make_err(
                                "invalid_envelope",
                                "",
                                first_diagnostic_message(ur.diagnostics(), "ActiveEnvelope unpack failed"));
                        }
                        fast_hit = true;
                    }
                }
            }
            if (!fast_hit) {
                ActiveTypeRegistry staging_reg;
                for (const auto& existing_t : engine.active_type_registry().list_types()) {
                    staging_reg.register_type(existing_t);
                }
                auto ur = ActiveEnvelope::unpack(envelope_view, staging_reg, unpacked);
                if (!ur.ok()) {
                    return make_err(
                        "invalid_envelope",
                        "",
                        first_diagnostic_message(ur.diagnostics(), "ActiveEnvelope unpack failed"));
                }
                envelope_type_needs_registration = (unpacked.type != nullptr);
            }
        }

        // Validate staged envelope type BEFORE registering into engine.active_type_registry()
        std::shared_ptr<const ActiveType> bound_type = engine.resolve_active_type(key);
        if (envelope_type_needs_registration) {
            // 1. Immutability: never allow overwriting an existing name@version with a different fingerprint
            if (auto existing = engine.active_type_registry().find_by_name_version(
                    unpacked.type->qualified_name())) {
                if (existing->type_fingerprint() != unpacked.type->type_fingerprint()) {
                    return make_err(
                        "type_conflict",
                        "",
                        "ActiveType '" + unpacked.type->qualified_name() +
                            "' is already registered with a different fingerprint");
                }
            }
            // 2. Non-admin family hijack guard: unprivileged principals cannot add new versions to an existing family
            if (principal_id != l3kv::INTERNAL_UID && principal_id != l3kv::ADMIN_UID) {
                if (engine.active_type_registry().find_latest(unpacked.type->name()) != nullptr) {
                    return make_err(
                        "unauthorized",
                        "",
                        "Non-admin principal cannot register a new version of existing ActiveType family '" +
                            unpacked.type->name() + "'");
                }
            }
            // 3. Bound-prefix anti-spoofing: reject incompatible envelope types before polluting registry
            if (bound_type) {
                const bool name_diff = (bound_type->name() != unpacked.type->name());
                const bool same_ver_fp_diff =
                    (bound_type->version() == unpacked.type->version() &&
                     bound_type->type_fingerprint() != unpacked.type->type_fingerprint());
                if (name_diff || same_ver_fp_diff) {
                    return make_err(
                        "type_mismatch",
                        "",
                        "ActiveEnvelope type conflicts with bound prefix governance (" +
                            bound_type->qualified_name() + ")");
                }
            }
        }

        // Resolve optional explicit ActiveType and verify consistency with envelope & bound prefix
        std::shared_ptr<const ActiveType> explicit_type;
        bool from_explicit_type_field = false;
        if (explicit_type_name.has_value()) {
            explicit_type = resolve_active_type_spec(engine.active_type_registry(), *explicit_type_name);
            if (explicit_type) {
                if (unpacked.type &&
                    unpacked.type->type_fingerprint() != explicit_type->type_fingerprint()) {
                    return make_err("type_mismatch", "", "'type' does not match unpacked ActiveEnvelope type");
                }
            } else if (unpacked.type &&
                       (unpacked.type->qualified_name() == *explicit_type_name ||
                        unpacked.type->name() == *explicit_type_name)) {
                explicit_type = unpacked.type;
            } else {
                return make_err("unknown_type", "", "ActiveType not registered: " + std::string(*explicit_type_name));
            }
            from_explicit_type_field = true;
        } else if (unpacked.type) {
            explicit_type = unpacked.type;
        }

        // Enforce bound-prefix governance: wire 'type' or 'envelope' cannot spoof past a bound prefix
        std::shared_ptr<const ActiveType> target_type = explicit_type;
        if (bound_type && explicit_type &&
            bound_type->type_fingerprint() != explicit_type->type_fingerprint()) {
            const bool name_diff = (bound_type->name() != explicit_type->name());
            const bool same_ver_fp_diff =
                (bound_type->version() == explicit_type->version() &&
                 bound_type->type_fingerprint() != explicit_type->type_fingerprint());
            if (from_explicit_type_field || name_diff || same_ver_fp_diff) {
                return make_err(
                    "type_mismatch",
                    "",
                    "ActiveType conflicts with bound prefix governance (" + bound_type->qualified_name() + ")");
            }
            // Same type family carried in envelope (e.g. older version): let bound prefix govern + migrate
            target_type = bound_type;
        }

        // Validate put payload / item count BEFORE committing staged type into registry
        lite3cpp::BufferView put_payload_view{};
        if (is_put) {
            if (has_explicit_payload) {
                put_payload_view = explicit_payload_view;
            } else if (has_envelope) {
                if (unpacked.items.size() != 1) {
                    return make_err(
                        "invalid_envelope",
                        "",
                        "put ActiveEnvelope must contain exactly 1 item");
                }
                put_payload_view = unpacked.items[0];
            } else {
                return make_err("missing_payload", "", "put requires 'payload' or 'envelope'");
            }
        }

        // All validation & anti-spoofing checks passed; commit staged ActiveType into registry
        if (envelope_type_needs_registration && unpacked.type) {
            engine.active_type_registry().register_type(unpacked.type);
        }

        if (is_put) {
            auto pr = engine.put_active(key, put_payload_view, target_type, principal_id, ctx_view);
            if (!pr.ok) {
                return make_err(error_code_to_string(pr.error), pr.check_name, pr.detail);
            }
            return lite3cpp::Buffer(std::vector<uint8_t>(
                put_payload_view.data(), put_payload_view.data() + put_payload_view.size()));
        }

        if (is_invoke) {
            lite3cpp::Buffer out(512);
            auto mr = engine.invoke_active_method(key, method, out, target_type, principal_id, ctx_view);
            if (!mr.ok) {
                return make_err(error_code_to_string(mr.error), mr.check_name, mr.detail);
            }
            return out;
        }

        // op == "create"
        std::shared_ptr<const ActiveType> create_type = target_type ? target_type : bound_type;
        if (!create_type) {
            return make_err("unknown_type", "", "create requires 'type', 'envelope', or bound prefix");
        }
        EvalFrame frame;
        lite3cpp::Buffer created(256);
        auto cr = create_type->create_object(created, frame, ctx_view, /*stamp_type_tags=*/true);
        if (!cr.ok) {
            return make_err(error_code_to_string(cr.error), cr.check_name, cr.detail);
        }
        auto pr = engine.put_active(key, created.view(), create_type, principal_id, ctx_view);
        if (!pr.ok) {
            return make_err(error_code_to_string(pr.error), pr.check_name, pr.detail);
        }
        return created;
    } catch (const std::exception& e) {
        return make_err("internal_error", "", e.what());
    } catch (...) {
        return make_err("internal_error", "", "unknown exception in execute_wire_active_call");
    }
}

}  // namespace l3kvg
