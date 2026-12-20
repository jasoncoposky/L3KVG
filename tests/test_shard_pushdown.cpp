#include "L3KVG/Engine.hpp"
#include "L3KVG/Query.hpp"
#include "L3KVG/ShardPushdown.hpp"

#include "engine/store.hpp"

#include "dendron/ast.hpp"
#include "dendron/codec_lite3.hpp"
#include "dendron/lens_lite3.hpp"

#include "buffer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <new>
#include <string>
#include <string_view>

namespace {

thread_local bool g_count_allocs = false;
thread_local uint64_t g_alloc_count = 0;

}  // namespace

void* operator new(std::size_t size) {
    if (g_count_allocs) {
        ++g_alloc_count;
    }
    if (size == 0) size = 1;
    void* p = std::malloc(size);
    if (!p) throw std::bad_alloc();
    return p;
}

void operator delete(void* ptr) noexcept {
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

using namespace dendron;
using namespace l3kvg;
using namespace lite3cpp::literals;

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view tag) {
        static std::atomic<uint64_t> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("l3kvg_pushdown_" + std::string(tag) + "_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "_" + std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

AstBuilder::NodeBuilder mk(AstBuilder& b, const Schema& s, std::string_view op) {
    auto id = s.find_op(op);
    EXPECT_TRUE(id.has_value()) << "Missing op: " << op;
    return b.node(*id, s.op_def(*id).category);
}

// Predicate: status == "active" && size >= ctx_get("min_size")
AstModule build_active_and_min_size_predicate(const Schema& schema) {
    AstBuilder b;
    b.set_schema_fingerprint(schema.fingerprint());
    const NodeId st = mk(b, schema, "lite3.lens.get")
                          .attr("path", Value::from_string("status"))
                          .build();
    const NodeId active = mk(b, schema, "core.literal.str")
                              .attr("value", Value::from_string("active"))
                              .build();
    const NodeId eq_active = mk(b, schema, "core.cmp.eq").child(st).child(active).build();

    const NodeId sz = mk(b, schema, "lite3.lens.get")
                          .attr("path", Value::from_string("size"))
                          .build();
    const NodeId min_sz = mk(b, schema, "lite3.lens.ctx_get")
                              .attr("path", Value::from_string("min_size"))
                              .build();
    const NodeId ge_min = mk(b, schema, "core.cmp.gte").child(sz).child(min_sz).build();

    const NodeId root = mk(b, schema, "core.logic.all_of").child(eq_active).child(ge_min).build();
    b.add_root(root);
    return b.build_mutable();
}

// Lens: project only {name, size} (dropping payload/blob fields)
AstModule build_slim_projection_lens(const Schema& schema) {
    AstBuilder b;
    b.set_schema_fingerprint(schema.fingerprint());
    const NodeId c_name = mk(b, schema, "lite3.lens.copy_field")
                              .attr("src", Value::from_string("name"))
                              .build();
    const NodeId c_size = mk(b, schema, "lite3.lens.copy_field")
                              .attr("src", Value::from_string("size"))
                              .build();
    const NodeId root = mk(b, schema, "core.control.seq").child(c_name).child(c_size).build();
    b.add_root(root);
    return b.build_mutable();
}

lite3cpp::Buffer make_record(std::string_view name,
                             std::string_view status,
                             std::string_view region,
                             int64_t size) {
    lite3cpp::Buffer buf(512);
    buf.init_object();
    buf.set_str(0, "name"_hk, name);
    buf.set_str(0, "status"_hk, status);
    buf.set_i64(0, "size"_hk, size);
    buf.set_str(0, "blob"_hk, std::string(128, 'Z'));
    size_t meta_ofs = buf.set_obj(0, "meta"_hk);
    buf.set_str(meta_ofs, "region"_hk, region);
    return buf;
}

TEST(L3KVGShardPushdown, ZeroAllocPredicateEvaluationAndFingerprintValidation) {
    auto schema = default_lens_schema();
    ASSERT_NE(schema, nullptr);

    AstModule ast = build_active_and_min_size_predicate(*schema);

    // Binary Lite3 round-trip preserves schema_fingerprint
    lite3cpp::Buffer enc_buf(512);
    auto enc = encode_lite3(ast, *schema, enc_buf);
    ASSERT_TRUE(enc.ok());
    auto compiled = CompiledShardPredicate::compile_lite3(enc_buf, schema);
    ASSERT_TRUE(compiled.ok());
    EXPECT_EQ(compiled.value()->schema_fingerprint(), schema->fingerprint());

    // Tampered fingerprint MUST fail closed
    AstModule bad_fp = build_active_and_min_size_predicate(*schema);
    bad_fp.schema_fingerprint = 0xDEADBEEFULL;
    auto bad_res = CompiledShardPredicate::compile(bad_fp, schema);
    EXPECT_FALSE(bad_res.ok());

    lite3cpp::Buffer ctx(64);
    ctx.init_object();
    ctx.set_i64(0, "min_size"_hk, 100);

    auto match_rec = make_record("f1", "active", "us-east", 250);
    auto miss_rec = make_record("f2", "archived", "us-east", 500);
    auto small_rec = make_record("f3", "active", "us-east", 50);

    dendron::EvalFrame frame;
    // Warm up
    ASSERT_TRUE(compiled.value()->matches(match_rec.view(), frame, ctx.view()));
    ASSERT_FALSE(compiled.value()->matches(miss_rec.view(), frame, ctx.view()));
    ASSERT_FALSE(compiled.value()->matches(small_rec.view(), frame, ctx.view()));

    // Hot path: 10,000 evaluations MUST perform 0 heap allocations!
    g_alloc_count = 0;
    g_count_allocs = true;
    int hits = 0;
    for (int i = 0; i < 10000; ++i) {
        hits += compiled.value()->matches(match_rec.view(), frame, ctx.view()) ? 1 : 0;
        hits += compiled.value()->matches(miss_rec.view(), frame, ctx.view()) ? 1 : 0;
    }
    g_count_allocs = false;

    EXPECT_EQ(hits, 10000);
    EXPECT_EQ(g_alloc_count, 0u);
}

TEST(L3KVGShardPushdown, ParallelShardScanWithPredicateAndLensProjection) {
    ScopedTempDir tmp("scan");
    Engine engine(tmp.path.string());

    // Seed 200 records spread across all 8 L3KV shards (no routing tag)
    for (int i = 0; i < 200; ++i) {
        const std::string key = "rec:" + std::to_string(i);
        const char* status = (i % 4 == 0) ? "active" : "archived";
        const char* region = (i % 2 == 0) ? "us-east" : "eu-west";
        auto buf = make_record("item_" + std::to_string(i), status, region, i * 10);
        engine.get_store()->put(
            key,
            std::string(reinterpret_cast<const char*>(buf.data()), buf.size()),
            l3kv::INTERNAL_UID);
    }

    auto schema = default_lens_schema();
    auto pred = CompiledShardPredicate::compile(build_active_and_min_size_predicate(*schema), schema);
    auto lens = CompiledLens::compile(build_slim_projection_lens(*schema), schema);
    ASSERT_TRUE(pred.ok());
    ASSERT_TRUE(lens.ok());

    lite3cpp::Buffer ctx(64);
    ctx.init_object();
    ctx.set_i64(0, "min_size"_hk, 1000);  // i >= 100 and i % 4 == 0 => 25 matches (100,104,...,196)

    ShardScanRequest req;
    req.prefix = "rec:";
    req.limit = 100;
    req.predicate = pred.value();
    req.projection_lens = lens.value();
    req.ctx = ctx.view();
    req.parallel = true;

    ShardScanResult res = engine.pushdown_scan(req);
    EXPECT_EQ(res.shards_visited, 8u);
    EXPECT_EQ(res.records_scanned, 200u);
    EXPECT_EQ(res.records_matched, 25u);
    ASSERT_EQ(res.rows.size(), 25u);

    // Every returned row was projected by the lens (blob stripped, size >= 1000)
    for (const auto& [k, val_buf] : res.rows) {
        EXPECT_TRUE(k.starts_with("rec:"));
        auto sz = val_buf.try_get_i64(0, "size"_hk);
        ASSERT_TRUE(sz.has_value());
        EXPECT_GE(*sz, 1000);
        EXPECT_TRUE(val_buf.try_get_str(0, "name"_hk).has_value());
        EXPECT_FALSE(val_buf.try_get_str(0, "blob"_hk).has_value());
    }

    // Also test single-shard routing-tag fast path: "tenant:{acme}:..." visits ONLY 1 shard!
    for (int i = 0; i < 20; ++i) {
        auto buf = make_record("t_" + std::to_string(i), "active", "us-east", 2000);
        engine.get_store()->put(
            "tenant:{acme}:" + std::to_string(i),
            std::string(reinterpret_cast<const char*>(buf.data()), buf.size()),
            l3kv::INTERNAL_UID);
    }
    req.prefix = "tenant:{acme}:";
    ShardScanResult routed = engine.pushdown_scan(req);
    EXPECT_EQ(routed.shards_visited, 1u);
    EXPECT_EQ(routed.records_matched, 20u);
}

TEST(L3KVGShardPushdown, GroupedAndGlobalAggregationPushdownWithWireRoundTrip) {
    ScopedTempDir tmp("agg");
    Engine engine(tmp.path.string());

    // 40 records across 2 regions, half active, half archived
    for (int i = 0; i < 40; ++i) {
        const std::string key = "obj:" + std::to_string(i);
        const char* status = (i % 2 == 0) ? "active" : "archived";
        const char* region = (i < 20) ? "us-east" : "eu-west";
        auto buf = make_record("o_" + std::to_string(i), status, region, (i + 1) * 10);
        engine.get_store()->put(
            key,
            std::string(reinterpret_cast<const char*>(buf.data()), buf.size()),
            l3kv::INTERNAL_UID);
    }

    auto schema = default_lens_schema();
    auto pred = CompiledShardPredicate::compile(build_active_and_min_size_predicate(*schema), schema);
    ASSERT_TRUE(pred.ok());

    lite3cpp::Buffer ctx(64);
    ctx.init_object();
    ctx.set_i64(0, "min_size"_hk, 0);

    ShardAggRequest req;
    req.prefix = "obj:";
    req.predicate = pred.value();
    req.group_by_path = "meta.region";  // Nested dotted path!
    req.metrics = {
        {"cnt", AggKind::Count, ""},
        {"total_size", AggKind::Sum, "size"},
        {"avg_size", AggKind::Avg, "size"},
        {"min_size", AggKind::Min, "size"},
        {"max_size", AggKind::Max, "size"},
    };
    req.ctx = ctx.view();

    ShardAggResult res = engine.pushdown_aggregate(req);
    EXPECT_EQ(res.records_scanned, 40u);
    EXPECT_EQ(res.records_matched, 20u);
    ASSERT_EQ(res.groups.size(), 2u);

    // us-east active: i = 0,2,4,...,18 -> sizes = 10,30,50,...,190 (10 items, sum=1000, avg=100, min=10, max=190)
    ASSERT_TRUE(res.groups.count("us-east") == 1);
    EXPECT_DOUBLE_EQ(res.groups.at("us-east").at("cnt"), 10.0);
    EXPECT_DOUBLE_EQ(res.groups.at("us-east").at("total_size"), 1000.0);
    EXPECT_DOUBLE_EQ(res.groups.at("us-east").at("avg_size"), 100.0);
    EXPECT_DOUBLE_EQ(res.groups.at("us-east").at("min_size"), 10.0);
    EXPECT_DOUBLE_EQ(res.groups.at("us-east").at("max_size"), 190.0);

    // eu-west active: i = 20,22,...,38 -> sizes = 210,230,...,390 (10 items, sum=3000, avg=300, min=210, max=390)
    ASSERT_TRUE(res.groups.count("eu-west") == 1);
    EXPECT_DOUBLE_EQ(res.groups.at("eu-west").at("cnt"), 10.0);
    EXPECT_DOUBLE_EQ(res.groups.at("eu-west").at("total_size"), 3000.0);
    EXPECT_DOUBLE_EQ(res.groups.at("eu-west").at("avg_size"), 300.0);
    EXPECT_DOUBLE_EQ(res.groups.at("eu-west").at("min_size"), 210.0);
    EXPECT_DOUBLE_EQ(res.groups.at("eu-west").at("max_size"), 390.0);

    // Verify wire serialization via execute_wire_pushdown
    lite3cpp::Buffer pred_bin(512);
    auto pred_enc = encode_lite3(build_active_and_min_size_predicate(*schema), *schema, pred_bin);
    ASSERT_TRUE(pred_enc.ok());

    lite3cpp::Buffer wire_req(1024);
    wire_req.init_object();
    wire_req.set_str(0, "mode"_hk, "aggregate");
    wire_req.set_str(0, "prefix"_hk, "obj:");
    wire_req.set_str(0, "group_by"_hk, "meta.region");
    wire_req.set_bytes(0, "predicate_ast"_hk, std::as_bytes(std::span(pred_bin.data(), pred_bin.size())));
    wire_req.set_bytes(0, "ctx"_hk, std::as_bytes(std::span(ctx.data(), ctx.size())));
    size_t metrics_arr = wire_req.set_arr(0, "metrics"_hk);
    size_t m0 = wire_req.arr_append_obj(metrics_arr);
    wire_req.set_str(m0, "name"_hk, "total_size");
    wire_req.set_str(m0, "kind"_hk, "sum");
    wire_req.set_str(m0, "path"_hk, "size");

    lite3cpp::Buffer wire_resp = execute_wire_pushdown(engine, wire_req.view());
    EXPECT_EQ(wire_resp.try_get_i64(0, "records_matched"_hk), 20);
    auto groups_ofs = wire_resp.try_get_obj(0, "groups"_hk);
    ASSERT_TRUE(groups_ofs.has_value());
    auto us_ofs = wire_resp.try_get_obj(*groups_ofs, "us-east"_hk);
    ASSERT_TRUE(us_ofs.has_value());
    EXPECT_DOUBLE_EQ(wire_resp.try_get_f64(*us_ofs, "total_size"_hk).value_or(-1.0), 1000.0);
}

TEST(L3KVGShardPushdown, QueryIntegrationWithDendronPredicateAndLens) {
    ScopedTempDir tmp("query");
    Engine engine(tmp.path.string());

    auto n1 = make_record("root", "active", "us-east", 500);
    auto n2 = make_record("keep_me", "active", "us-east", 1500);
    auto n3 = make_record("skip_archived", "archived", "us-east", 2000);
    auto n4 = make_record("skip_small", "active", "us-east", 50);

    engine.put_node(1, std::string(reinterpret_cast<const char*>(n1.data()), n1.size()));
    engine.put_node(2, std::string(reinterpret_cast<const char*>(n2.data()), n2.size()));
    engine.put_node(3, std::string(reinterpret_cast<const char*>(n3.data()), n3.size()));
    engine.put_node(4, std::string(reinterpret_cast<const char*>(n4.data()), n4.size()));
    engine.add_edge(1, "OWNS", 1.0, 2);
    engine.add_edge(1, "OWNS", 1.0, 3);
    engine.add_edge(1, "OWNS", 1.0, 4);

    auto schema = default_lens_schema();
    // Predicate: status == "active" && size >= 1000
    AstBuilder b;
    b.set_schema_fingerprint(schema->fingerprint());
    const NodeId c1 = mk(b, *schema, "core.cmp.eq")
                          .child(mk(b, *schema, "lite3.lens.get").attr("path", Value::from_string("status")).build())
                          .child(mk(b, *schema, "core.literal.str").attr("value", Value::from_string("active")).build())
                          .build();
    const NodeId c2 = mk(b, *schema, "core.cmp.gte")
                          .child(mk(b, *schema, "lite3.lens.get").attr("path", Value::from_string("size")).build())
                          .child(mk(b, *schema, "core.literal.i64").attr("value", Value::from_i64(1000)).build())
                          .build();
    const NodeId root = mk(b, *schema, "core.logic.all_of").child(c1).child(c2).build();
    b.add_root(root);

    AstModule pred_ast = b.build_mutable();
    auto pred = CompiledShardPredicate::compile(pred_ast, schema);
    auto lens = CompiledLens::compile(build_slim_projection_lens(*schema), schema);
    ASSERT_TRUE(pred.ok());
    ASSERT_TRUE(lens.ok());

    lite3cpp::Buffer projected = engine.query()
                                     .match_id(1, "a")
                                     .out("OWNS")
                                     .as("b")
                                     .with_predicate(pred.value(), "b")
                                     .with_lens(lens.value(), "b")
                                     .execute_to_buffer();

    ASSERT_EQ(projected.view().arr_size(0), 1u);
    auto bytes = projected.view().arr_try_get_bytes(0, 0);
    ASSERT_TRUE(bytes.has_value());
    auto obj = lite3cpp::Buffer::from_view(
        reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size());
    EXPECT_EQ(obj.try_get_str(0, "name"_hk), "keep_me");
    EXPECT_EQ(obj.try_get_i64(0, "size"_hk), 1500);
    EXPECT_FALSE(obj.try_get_str(0, "blob"_hk).has_value());

    // Verify federated Query::resume with binary predicate_ast + lens_ast
    lite3cpp::Buffer pred_bin(512);
    ASSERT_TRUE(encode_lite3(pred_ast, *schema, pred_bin).ok());
    lite3cpp::Buffer lens_bin(512);
    ASSERT_TRUE(encode_lite3(build_slim_projection_lens(*schema), *schema, lens_bin).ok());

    lite3cpp::Buffer resume_buf(2048);
    resume_buf.init_object();
    resume_buf.set_str(0, "predicate_target_alias"_hk, "a");
    resume_buf.set_bytes(0, "predicate_ast"_hk,
                         std::as_bytes(std::span(pred_bin.data(), pred_bin.size())));
    resume_buf.set_str(0, "lens_target_alias"_hk, "a");
    resume_buf.set_bytes(0, "lens_ast"_hk,
                         std::as_bytes(std::span(lens_bin.data(), lens_bin.size())));

    lite3cpp::Buffer resumed = engine.query()
                                   .resume({2, 3, 4}, resume_buf)
                                   .execute_to_buffer();
    ASSERT_EQ(resumed.view().arr_size(0), 1u);
}

TEST(L3KVGShardPushdown, ThroughputBenchmarkPushdownVsNaiveScan) {
    ScopedTempDir tmp("bench");
    Engine engine(tmp.path.string());

    constexpr int kNumRecords = 40000;
    const char* regions[4] = {"us-east", "us-west", "eu-west", "ap-south"};
    for (int i = 0; i < kNumRecords; ++i) {
        auto buf = make_record("r_" + std::to_string(i),
                               (i % 10 == 0) ? "active" : "archived",
                               regions[i & 3],
                               (i % 1000) * 10);
        engine.get_store()->put(
            "bench:" + std::to_string(i),
            std::string(reinterpret_cast<const char*>(buf.data()), buf.size()),
            l3kv::INTERNAL_UID);
    }

    auto schema = default_lens_schema();
    auto pred = CompiledShardPredicate::compile(build_active_and_min_size_predicate(*schema), schema);
    ASSERT_TRUE(pred.ok());

    lite3cpp::Buffer ctx(64);
    ctx.init_object();
    ctx.set_i64(0, "min_size"_hk, 5000);

    // 1. Naive scan_kv_prefix + client-side filter & sum
    auto t0 = std::chrono::steady_clock::now();
    auto naive_rows = engine.scan_kv_prefix("bench:", "", kNumRecords + 1);
    uint64_t naive_matched = 0;
    double naive_sum = 0.0;
    for (const auto& [k, b] : naive_rows) {
        auto st = b.try_get_str(0, "status"_hk);
        auto sz = b.try_get_i64(0, "size"_hk);
        if (st && *st == "active" && sz && *sz >= 5000) {
            ++naive_matched;
            naive_sum += static_cast<double>(*sz);
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    const double naive_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();

    // 2. Parallel shard aggregation pushdown (5 iterations for steady-state measurement)
    ShardAggRequest areq;
    areq.prefix = "bench:";
    areq.predicate = pred.value();
    areq.group_by_path = "meta.region";
    areq.metrics = {
        {"cnt", AggKind::Count, ""},
        {"sum", AggKind::Sum, "size"},
    };
    areq.ctx = ctx.view();
    areq.parallel = true;

    ShardAggResult agg_res = engine.pushdown_aggregate(areq);  // warm-up
    constexpr int kIters = 5;
    auto t2 = std::chrono::steady_clock::now();
    for (int it = 0; it < kIters; ++it) {
        agg_res = engine.pushdown_aggregate(areq);
    }
    auto t3 = std::chrono::steady_clock::now();
    const double pushdown_ms =
        std::chrono::duration<double, std::milli>(t3 - t2).count() / kIters;
    const double rec_per_sec = (kNumRecords / (pushdown_ms / 1000.0));

    EXPECT_EQ(agg_res.records_scanned, static_cast<uint64_t>(kNumRecords));
    EXPECT_EQ(agg_res.records_matched, naive_matched);
    double pushed_sum = 0.0;
    for (const auto& [g, m] : agg_res.groups) {
        pushed_sum += m.at("sum");
    }
    EXPECT_DOUBLE_EQ(pushed_sum, naive_sum);

    std::printf("[ShardPushdown Bench] %d records (8 shards): naive=%.2f ms vs pushdown_agg=%.2f ms "
                "(%.2f M rec/s, %.1fx speedup)\n",
                kNumRecords, naive_ms, pushdown_ms, rec_per_sec / 1e6,
                pushdown_ms > 0.0 ? (naive_ms / pushdown_ms) : 0.0);
}

TEST(L3KVGShardPushdown, CompiledAstCacheReuseOnWirePushdown) {
    ScopedTempDir tmp("ast_cache");
    Engine engine(tmp.path.string());

    auto rec = make_record("alpha", "active", "us-east", 2500);
    engine.get_store()->put(
        "item:1",
        std::string(reinterpret_cast<const char*>(rec.data()), rec.size()),
        l3kv::INTERNAL_UID);

    auto schema = default_lens_schema();
    lite3cpp::Buffer pred_bin(512);
    ASSERT_TRUE(encode_lite3(build_active_and_min_size_predicate(*schema), *schema, pred_bin).ok());
    lite3cpp::Buffer lens_bin(512);
    ASSERT_TRUE(encode_lite3(build_slim_projection_lens(*schema), *schema, lens_bin).ok());

    lite3cpp::Buffer ctx(64);
    ctx.init_object();
    ctx.set_i64(0, "min_size"_hk, 100);

    lite3cpp::Buffer env(2048);
    env.init_object();
    env.set_str(0, "mode"_hk, "scan");
    env.set_str(0, "prefix"_hk, "item:");
    env.set_i64(0, "limit"_hk, 10);
    env.set_bytes(0, "predicate_ast"_hk, std::as_bytes(std::span(pred_bin.data(), pred_bin.size())));
    env.set_bytes(0, "lens_ast"_hk, std::as_bytes(std::span(lens_bin.data(), lens_bin.size())));
    env.set_bytes(0, "ctx"_hk, std::as_bytes(std::span(ctx.data(), ctx.size())));

    clear_compiled_ast_cache();
    auto r1 = execute_wire_pushdown(engine, env.view());
    EXPECT_EQ(r1.try_get_i64(0, "records_matched"_hk), 1);
    const auto st1 = compiled_ast_cache_stats();
    EXPECT_EQ(st1.misses, 2u);
    EXPECT_EQ(st1.hits, 0u);
    EXPECT_EQ(st1.predicate_entries, 1u);
    EXPECT_EQ(st1.lens_entries, 1u);

    auto r2 = execute_wire_pushdown(engine, env.view());
    EXPECT_EQ(r2.try_get_i64(0, "records_matched"_hk), 1);
    const auto st2 = compiled_ast_cache_stats();
    EXPECT_EQ(st2.misses, 2u);
    EXPECT_EQ(st2.hits, 2u);
}

TEST(L3KVGShardPushdown, PartialAggregationWireAndFederatedMerge) {
    ScopedTempDir tmp_a("partial_a");
    ScopedTempDir tmp_b("partial_b");
    Engine peer_a(tmp_a.path.string());
    Engine peer_b(tmp_b.path.string());

    // Skewed counts across peers so naive avg-of-avgs would be wrong:
    // Peer A ("us-east"): 2 active records with sizes 10, 30 (sum=40, avg=20, min=10, max=30)
    // Peer B ("us-east"): 6 active records with sizes 100, 200, 300, 400, 500, 600 (sum=2100, avg=350)
    // Exact global ("us-east"): count=8, sum=2140, avg=267.5, min=10, max=600
    for (int i = 0; i < 2; ++i) {
        auto buf = make_record("a_" + std::to_string(i), "active", "us-east", 10 + i * 20);
        peer_a.get_store()->put("fed:a:" + std::to_string(i),
                                std::string(reinterpret_cast<const char*>(buf.data()), buf.size()),
                                l3kv::INTERNAL_UID);
    }
    for (int i = 1; i <= 6; ++i) {
        auto buf = make_record("b_" + std::to_string(i), "active", "us-east", i * 100);
        peer_b.get_store()->put("fed:b:" + std::to_string(i),
                                std::string(reinterpret_cast<const char*>(buf.data()), buf.size()),
                                l3kv::INTERNAL_UID);
    }

    auto make_partial_req = []() {
        lite3cpp::Buffer req(512);
        req.init_object();
        req.set_str(0, "mode"_hk, "aggregate");
        req.set_str(0, "prefix"_hk, "fed:");
        req.set_str(0, "group_by"_hk, "meta.region");
        req.set_bool(0, "partial"_hk, true);
        size_t marr = req.set_arr(0, "metrics"_hk);
        auto add_m = [&](const char* name, const char* kind, const char* path) {
            size_t m = req.arr_append_obj(marr);
            req.set_str(m, "name"_hk, name);
            req.set_str(m, "kind"_hk, kind);
            req.set_str(m, "path"_hk, path);
        };
        add_m("cnt", "count", "");
        add_m("total", "sum", "size");
        add_m("avg_sz", "avg", "size");
        add_m("min_sz", "min", "size");
        add_m("max_sz", "max", "size");
        return req;
    };

    lite3cpp::Buffer req = make_partial_req();
    lite3cpp::Buffer resp_a = execute_wire_pushdown(peer_a, req.view());
    lite3cpp::Buffer resp_b = execute_wire_pushdown(peer_b, req.view());

    EXPECT_TRUE(resp_a.try_get_bool(0, "partial"_hk).value_or(false));
    EXPECT_TRUE(resp_b.try_get_bool(0, "partial"_hk).value_or(false));

    std::vector<AggMetricSpec> specs = {
        {"cnt", AggKind::Count, ""},
        {"total", AggKind::Sum, "size"},
        {"avg_sz", AggKind::Avg, "size"},
        {"min_sz", AggKind::Min, "size"},
        {"max_sz", AggKind::Max, "size"},
    };
    const std::array<lite3cpp::BufferView, 2> views = {resp_a.view(), resp_b.view()};
    ShardAggResult merged;
    ASSERT_TRUE(ShardAggResult::merge_partial_buffers(views, specs, merged));

    EXPECT_EQ(merged.records_scanned, 8u);
    EXPECT_EQ(merged.records_matched, 8u);
    ASSERT_EQ(merged.groups.count("us-east"), 1u);
    const auto& g = merged.groups.at("us-east");
    EXPECT_DOUBLE_EQ(g.at("cnt"), 8.0);
    EXPECT_DOUBLE_EQ(g.at("total"), 2140.0);
    EXPECT_DOUBLE_EQ(g.at("avg_sz"), 267.5);
    EXPECT_DOUBLE_EQ(g.at("min_sz"), 10.0);
    EXPECT_DOUBLE_EQ(g.at("max_sz"), 600.0);
}

}  // namespace
