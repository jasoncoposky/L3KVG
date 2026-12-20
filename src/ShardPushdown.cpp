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

}  // namespace

// ============================================================================
// CompiledShardPredicate
// ============================================================================

Result<std::shared_ptr<const CompiledShardPredicate>> CompiledShardPredicate::compile(
    const AstModule& raw_ast,
    std::shared_ptr<const Schema> schema,
    ExecLimits limits) {
    try {
        if (!schema) {
            schema = default_lens_schema();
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

        PassManager pm;
        pm.add_transform(&constant_fold);
        pm.add_transform(&normalize_in_sets);
        pm.enable_bind_locals(true);
        auto mod_res = pm.run(raw_ast, *schema);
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
        bind_lite3_lens_handlers(*engine, *schema);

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
    ExecLimits limits) {
    try {
        if (!schema) {
            schema = default_lens_schema();
        }
        auto dec = decode_json(json, *schema);
        if (!dec.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                dec.diagnostics());
        }
        return compile(dec.value(), std::move(schema), limits);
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
    ExecLimits limits) {
    try {
        if (!schema) {
            schema = default_lens_schema();
        }
        auto dec = decode_lite3(buf, *schema);
        if (!dec.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                dec.diagnostics());
        }
        return compile(dec.value(), std::move(schema), limits);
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

        HostContext host;
        host.set(kLensContextHostSlot, &lctx);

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
    const bool has_group_by = !group_path.empty();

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
                    const std::string_view gk = group_path.read_group_key(view, g_scratch);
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
                    if (spec.kind == AggKind::Count && metric_paths[mi].empty()) {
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

    if (req_env.size() < lite3cpp::config::node_size) {
        return make_err("invalid_pushdown_envelope");
    }

    const std::string_view mode = req_env.try_get_str(0, "mode"_hk).value_or("scan");
    const std::string_view prefix = req_env.try_get_str(0, "prefix"_hk).value_or("");
    const std::string_view start_key = req_env.try_get_str(0, "start_key"_hk).value_or("");

    // Compile optional predicate (binary Lite3 or JSON string) via bounded AST cache
    std::shared_ptr<const CompiledShardPredicate> pred;
    const auto pval = req_env.try_get_value(0, "predicate_ast"_hk);
    if (pval.type == lite3cpp::Type::Bytes) {
        auto res = compile_shard_predicate_cached(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(pval.bytes.data()),
                                     pval.bytes.size()),
            /*is_binary_lite3=*/true);
        if (!res.ok()) return make_err("predicate_compile_failed");
        pred = std::move(res.value());
    } else if (pval.type == lite3cpp::Type::String) {
        auto res = compile_shard_predicate_cached(
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(pval.str.data()),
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
        areq.ctx = ctx_view;

        if (auto marr = req_env.try_get_arr(0, "metrics"_hk)) {
            const uint32_t n = req_env.arr_size(*marr);
            areq.metrics.reserve(n);
            for (uint32_t i = 0; i < n; ++i) {
                if (auto mofs = req_env.arr_try_get_obj(*marr, i)) {
                    AggMetricSpec spec;
                    spec.name.assign(req_env.try_get_str(*mofs, "name"_hk).value_or("m"));
                    spec.kind = parse_agg_kind(req_env.try_get_str(*mofs, "kind"_hk).value_or("count"));
                    spec.value_path.assign(req_env.try_get_str(*mofs, "path"_hk).value_or(""));
                    areq.metrics.push_back(std::move(spec));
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

}  // namespace l3kvg
