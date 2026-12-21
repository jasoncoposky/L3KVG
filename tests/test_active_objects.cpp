#include "L3KVG/Engine.hpp"
#include "L3KVG/KeyBuilder.hpp"
#include "L3KVG/Node.hpp"
#include "L3KVG/ShardPushdown.hpp"

#include "dendron/active_lite3.hpp"
#include "dendron/ast.hpp"
#include "dendron/codec_lite3.hpp"
#include "dendron/lens_lite3.hpp"
#include "engine/store.hpp"

#include "buffer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace dendron;
using namespace l3kvg;
using namespace lite3cpp::literals;

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view tag) {
        static std::atomic<uint64_t> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("l3kvg_active_" + std::string(tag) + "_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "_" + std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

AstBuilder::NodeBuilder make_node(AstBuilder& b, const Schema& schema, std::string_view op_name) {
    auto op_id = schema.find_op(op_name);
    EXPECT_TRUE(op_id.has_value()) << "Missing op: " << op_name;
    const OpDef& def = schema.op_def(*op_id);
    return b.node(*op_id, def.category);
}

std::shared_ptr<const ActiveType> compile_lock_type(std::string_view name = "test.Lock",
                                                    std::string_view version = "1") {
    auto schema = default_active_schema();
    ActiveTypeDef def;
    def.name = std::string(name);
    def.version = std::string(version);
    def.fields.push_back(FieldSpec{"worm", kTypeInt64, true, {}, int64_t{0}, {}, {}, {}});

    // Constructor: worm = ctx_get("initial_worm")
    {
        AstBuilder b;
        NodeId s = make_node(b, *schema, "lite3.lens.set")
                       .attr("key", Value::from_string("worm"))
                       .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                  .attr("path", Value::from_string("initial_worm"))
                                  .build())
                       .build();
        b.add_root(s);
        def.constructor = ActiveMethodDef{"constructor", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""};
    }

    // Transition guard: new_get("worm") >= old_get("worm")
    {
        AstBuilder b;
        NodeId g = make_node(b, *schema, "core.cmp.gte")
                       .child(make_node(b, *schema, "lite3.active.new_get")
                                  .attr("path", Value::from_string("worm"))
                                  .build())
                       .child(make_node(b, *schema, "lite3.active.old_get")
                                  .attr("path", Value::from_string("worm"))
                                  .build())
                       .build();
        b.add_root(g);
        def.transition_guards.emplace_back("worm_monotonic", std::make_shared<AstModule>(b.build_mutable()));
    }

    // Method set_worm: copy_all + set("worm", ctx_get("target"))
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId set_w = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("worm"))
                           .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                      .attr("path", Value::from_string("target"))
                                      .build())
                           .build();
        NodeId seq = make_node(b, *schema, "core.control.seq").child(c_all).child(set_w).build();
        b.add_root(seq);
        def.methods.push_back(ActiveMethodDef{"set_worm", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""});
    }

    auto compiled = ActiveType::compile(def);
    EXPECT_TRUE(compiled.ok());
    return compiled.value();
}

std::shared_ptr<const CompiledLens> compile_set_worm_lens(int64_t new_worm) {
    auto schema = default_lens_schema();
    AstBuilder b;
    NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
    NodeId set_w = make_node(b, *schema, "lite3.lens.set")
                       .attr("key", Value::from_string("worm"))
                       .child(make_node(b, *schema, "core.literal.i64")
                                  .attr("value", Value::from_i64(new_worm))
                                  .build())
                       .build();
    NodeId seq = make_node(b, *schema, "core.control.seq").child(c_all).child(set_w).build();
    b.add_root(seq);
    auto compiled = CompiledLens::compile(b.build_mutable(), schema);
    EXPECT_TRUE(compiled.ok());
    return compiled.value();
}

int64_t read_stored_i64(Engine& engine, std::string_view key, const lite3cpp::HashedKey& field) {
    auto blob = engine.get_store()->get_blob(key);
    EXPECT_NE(blob, nullptr);
    if (!blob) return -999999;
    auto bv = blob->view();
    lite3cpp::BufferView view(bv.data(), bv.size());
    auto val = view.try_get_i64(0, field);
    EXPECT_TRUE(val.has_value());
    return val.value_or(-999999);
}

TEST(L3KVGActiveObjects, PutActiveAndInvokeMethodWithTransitionGuard) {
    ScopedTempDir tmp("put_invoke");
    Engine engine(tmp.path.string());

    auto lock_type = compile_lock_type();
    engine.bind_active_type_prefix("locks:", lock_type);

    EvalFrame frame;
    lite3cpp::Buffer args(128), obj(256);
    args.init_object();
    args.set_i64(0, "initial_worm"_hk, 100);
    ASSERT_TRUE(lock_type->create_object(obj, frame, args.view(), /*stamp_type_tags=*/true).ok);

    // Create initial active object under "locks:a"
    auto put_ok = engine.put_active("locks:a", obj.view());
    ASSERT_TRUE(put_ok.ok);
    EXPECT_EQ(read_stored_i64(engine, "locks:a", "worm"_hk), 100);

    // Extend worm 100 -> 200 succeeds
    lite3cpp::Buffer ctx(128), out(256);
    ctx.init_object();
    ctx.set_i64(0, "target"_hk, 200);
    auto ext_res = engine.invoke_active_method("locks:a", "set_worm", out, nullptr, INTERNAL_UID, ctx.view());
    ASSERT_TRUE(ext_res.ok);
    EXPECT_EQ(out.try_get_i64(0, "worm"_hk), 200);
    EXPECT_EQ(read_stored_i64(engine, "locks:a", "worm"_hk), 200);

    // Shorten worm 200 -> 50 rejected fail-closed, clears out, storage unchanged
    ctx.set_i64(0, "target"_hk, 50);
    auto short_res = engine.invoke_active_method("locks:a", "set_worm", out, nullptr, INTERNAL_UID, ctx.view());
    ASSERT_FALSE(short_res.ok);
    EXPECT_EQ(short_res.check_name, "worm_monotonic");
    EXPECT_EQ(out.size(), 0u);
    EXPECT_EQ(read_stored_i64(engine, "locks:a", "worm"_hk), 200);

    // Direct put_active attempting to shorten 200 -> 150 also rejected fail-closed
    lite3cpp::Buffer bad_put(256);
    bad_put.init_object();
    bad_put.set_i64(0, "worm"_hk, 150);
    auto bad_put_res = engine.put_active("locks:a", bad_put.view());
    ASSERT_FALSE(bad_put_res.ok);
    EXPECT_EQ(bad_put_res.check_name, "worm_monotonic");
    EXPECT_EQ(read_stored_i64(engine, "locks:a", "worm"_hk), 200);

    // Fail-closed edge cases: missing key, empty key, unresolved type
    auto missing_res = engine.invoke_active_method("locks:missing", "set_worm", out, nullptr, INTERNAL_UID, ctx.view());
    ASSERT_FALSE(missing_res.ok);
    EXPECT_EQ(out.size(), 0u);

    auto empty_put = engine.put_active("", obj.view());
    ASSERT_FALSE(empty_put.ok);

    lite3cpp::Buffer untagged(128);
    untagged.init_object();
    untagged.set_i64(0, "worm"_hk, 10);
    auto unknown_res = engine.put_active("unbound:x", untagged.view());
    ASSERT_FALSE(unknown_res.ok);
    EXPECT_EQ(unknown_res.error, ErrorCode::UnknownOp);
}

TEST(L3KVGActiveObjects, StrictPrefixInterceptionBlocksBadPutNodeAndTransformBlob) {
    ScopedTempDir tmp("intercept");
    Engine engine(tmp.path.string());

    auto lock_type = compile_lock_type();
    engine.bind_active_type_prefix("n:", lock_type);

    // Valid put_node succeeds
    lite3cpp::Buffer init_buf(256);
    init_buf.init_object();
    init_buf.set_i64(0, "worm"_hk, 100);
    ASSERT_NO_THROW(engine.put_node(101, std::string(reinterpret_cast<const char*>(init_buf.data()), init_buf.size())));
    const std::string node_key(KeyBuilder::node_key(101));
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Prime node cache
    auto cached = engine.get_node(101);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(cached->get_attribute<int64_t>("worm"), 100);

    // Invalid shape put_node (missing required worm / negative worm / malformed JSON) fails closed without modifying storage
    EXPECT_THROW(engine.put_node(101, R"({"other": 1})"), std::runtime_error);
    EXPECT_THROW(engine.put_node(101, R"({"worm": -5})"), std::runtime_error);
    EXPECT_THROW(engine.put_node(101, "{not valid json"), std::runtime_error);
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Invalid transition put_node (100 -> 50) fails closed for both JSON and binary payloads
    EXPECT_THROW(engine.put_node(101, R"({"worm": 50})"), std::runtime_error);
    lite3cpp::Buffer bad_bin(128);
    bad_bin.init_object();
    bad_bin.set_i64(0, "worm"_hk, 50);
    EXPECT_THROW(engine.put_node(101, std::string(reinterpret_cast<const char*>(bad_bin.data()), bad_bin.size())),
                 std::runtime_error);
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Valid transition put_node (100 -> 150) succeeds and invalidates cache
    ASSERT_NO_THROW(engine.put_node(101, R"({"worm": 150})"));
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 150);
    auto reloaded = engine.get_node(101);
    ASSERT_NE(reloaded, nullptr);
    EXPECT_EQ(reloaded->get_attribute<int64_t>("worm"), 150);

    // Invalid transform_blob (150 -> 40) fails closed, clears out, storage unchanged
    auto shrink_lens = compile_set_worm_lens(40);
    lite3cpp::Buffer out(256);
    EXPECT_FALSE(engine.transform_blob(node_key, *shrink_lens, out));
    EXPECT_EQ(out.size(), 0u);
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 150);

    // Valid transform_blob (150 -> 250) succeeds and invalidates cache
    auto extend_lens = compile_set_worm_lens(250);
    ASSERT_TRUE(engine.transform_blob(node_key, *extend_lens, out));
    EXPECT_EQ(out.try_get_i64(0, "worm"_hk), 250);
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 250);
    auto reloaded2 = engine.get_node(101);
    ASSERT_NE(reloaded2, nullptr);
    EXPECT_EQ(reloaded2->get_attribute<int64_t>("worm"), 250);

    // put_active and invoke_active_method on n:{hex} invalidate node cache as well
    lite3cpp::Buffer ctx(128);
    ctx.init_object();
    ctx.set_i64(0, "target"_hk, 300);
    ASSERT_TRUE(engine.invoke_active_method(node_key, "set_worm", out, nullptr, INTERNAL_UID, ctx.view()).ok);
    auto reloaded3 = engine.get_node(101);
    ASSERT_NE(reloaded3, nullptr);
    EXPECT_EQ(reloaded3->get_attribute<int64_t>("worm"), 300);

    lite3cpp::Buffer put_buf(128);
    put_buf.init_object();
    put_buf.set_i64(0, "worm"_hk, 350);
    ASSERT_TRUE(engine.put_active(node_key, put_buf.view()).ok);
    auto reloaded4 = engine.get_node(101);
    ASSERT_NE(reloaded4, nullptr);
    EXPECT_EQ(reloaded4->get_attribute<int64_t>("worm"), 350);

    // Unbound prefix is completely unaffected by "n:" binding
    lite3cpp::Buffer raw_buf(128);
    raw_buf.init_object();
    raw_buf.set_i64(0, "worm"_hk, 100);
    engine.get_store()->put("raw:1", std::string(reinterpret_cast<const char*>(raw_buf.data()), raw_buf.size()));
    ASSERT_TRUE(engine.transform_blob("raw:1", *shrink_lens, out));
    EXPECT_EQ(out.try_get_i64(0, "worm"_hk), 40);
    EXPECT_EQ(read_stored_i64(engine, "raw:1", "worm"_hk), 40);

    // Empty prefix / null type bindings are ignored; const registry accessor works
    const Engine& const_engine = engine;
    const size_t reg_before = const_engine.active_type_registry().size();
    engine.bind_active_type_prefix("", lock_type);
    engine.bind_active_type_prefix("ignored:", nullptr);
    EXPECT_EQ(const_engine.active_type_registry().size(), reg_before);
    EXPECT_EQ(engine.resolve_active_type("ignored:1"), nullptr);

    // After unbinding "n:", put_node allows arbitrary writes again
    EXPECT_TRUE(engine.unbind_active_type_prefix("n:"));
    EXPECT_FALSE(engine.unbind_active_type_prefix("n:"));
    ASSERT_NO_THROW(engine.put_node(101, R"({"worm": 10})"));
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 10);
}

TEST(L3KVGActiveObjects, SpoofedTypeTagCannotBypassBoundPrefixAndUnboundTaggedBuffersUnaffected) {
    ScopedTempDir tmp("antispoof");
    Engine engine(tmp.path.string());

    auto lock_type = compile_lock_type();

    // Register a permissive ActiveType (no required fields, no invariants, no transition guards)
    ActiveTypeDef permissive_def;
    permissive_def.name = "permissive.Any";
    permissive_def.version = "1";
    auto permissive_compiled = ActiveType::compile(permissive_def);
    ASSERT_TRUE(permissive_compiled.ok());
    auto permissive_type = permissive_compiled.value();
    ASSERT_TRUE(engine.active_type_registry().register_type(permissive_type));

    // Bind "n:" strictly to test.Lock@1
    engine.bind_active_type_prefix("n:", lock_type);

    lite3cpp::Buffer init_buf(256);
    init_buf.init_object();
    init_buf.set_i64(0, "worm"_hk, 100);
    ASSERT_NO_THROW(engine.put_node(101, std::string(reinterpret_cast<const char*>(init_buf.data()), init_buf.size())));
    const std::string node_key(KeyBuilder::node_key(101));
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Craft a spoofed payload stamped with permissive.Any@1 and violating test.Lock@1 (worm = 10 < 100)
    lite3cpp::Buffer spoofed(256);
    spoofed.init_object();
    spoofed.set_str(0, "__type"_hk, "permissive.Any@1");
    spoofed.set_i64(0, "__fp"_hk, static_cast<int64_t>(permissive_type->type_fingerprint()));
    spoofed.set_i64(0, "worm"_hk, 10);

    // Bound prefix MUST win over spoofed buffer tags in resolve_active_type
    auto resolved = engine.resolve_active_type(node_key, spoofed.view());
    ASSERT_NE(resolved, nullptr);
    EXPECT_EQ(resolved->qualified_name(), "test.Lock@1");

    // Spoofed put_node MUST fail closed without mutating storage
    EXPECT_THROW(
        engine.put_node(101, std::string(reinterpret_cast<const char*>(spoofed.data()), spoofed.size())),
        std::runtime_error);
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Spoofed put_active MUST fail closed without mutating storage
    auto bad_active = engine.put_active(node_key, spoofed.view());
    ASSERT_FALSE(bad_active.ok);
    EXPECT_EQ(bad_active.check_name, "worm_monotonic");
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Spoofed transform_blob lens that stamps permissive.Any@1 and shrinks worm to 10 MUST fail closed
    auto lens_schema = default_lens_schema();
    AstBuilder lb;
    NodeId c_all = make_node(lb, *lens_schema, "lite3.lens.copy_all").build();
    NodeId set_t = make_node(lb, *lens_schema, "lite3.lens.set")
                       .attr("key", Value::from_string("__type"))
                       .child(make_node(lb, *lens_schema, "core.literal.str")
                                  .attr("value", Value::from_string("permissive.Any@1"))
                                  .build())
                       .build();
    NodeId set_fp = make_node(lb, *lens_schema, "lite3.lens.set")
                        .attr("key", Value::from_string("__fp"))
                        .child(make_node(lb, *lens_schema, "core.literal.i64")
                                   .attr("value", Value::from_i64(static_cast<int64_t>(permissive_type->type_fingerprint())))
                                   .build())
                        .build();
    NodeId set_w = make_node(lb, *lens_schema, "lite3.lens.set")
                       .attr("key", Value::from_string("worm"))
                       .child(make_node(lb, *lens_schema, "core.literal.i64")
                                  .attr("value", Value::from_i64(10))
                                  .build())
                       .build();
    NodeId seq = make_node(lb, *lens_schema, "core.control.seq")
                     .child(c_all)
                     .child(set_t)
                     .child(set_fp)
                     .child(set_w)
                     .build();
    lb.add_root(seq);
    auto spoof_lens = CompiledLens::compile(lb.build_mutable(), lens_schema);
    ASSERT_TRUE(spoof_lens.ok());

    lite3cpp::Buffer out(256);
    EXPECT_FALSE(engine.transform_blob(node_key, *spoof_lens.value(), out));
    EXPECT_EQ(out.size(), 0u);
    EXPECT_EQ(read_stored_i64(engine, node_key, "worm"_hk), 100);

    // Now unbind "n:" and bind an UNRELATED prefix "locks:" so has_active_prefixes_ remains true.
    // Tagged buffers on unbound prefixes ("raw:", "n:") MUST be completely unaffected by transform_blob and put_node.
    ASSERT_TRUE(engine.unbind_active_type_prefix("n:"));
    engine.bind_active_type_prefix("locks:", lock_type);

    lite3cpp::Buffer tagged_lock(256);
    tagged_lock.init_object();
    tagged_lock.set_str(0, "__type"_hk, "test.Lock@1");
    tagged_lock.set_i64(0, "__fp"_hk, static_cast<int64_t>(lock_type->type_fingerprint()));
    tagged_lock.set_i64(0, "worm"_hk, 100);
    const std::string tagged_bytes(reinterpret_cast<const char*>(tagged_lock.data()), tagged_lock.size());

    // Unbound "raw:" with test.Lock@1-tagged buffer: shrinking transform_blob succeeds unaffected
    engine.get_store()->put("raw:tagged", tagged_bytes);
    auto shrink_lens = compile_set_worm_lens(25);
    ASSERT_TRUE(engine.transform_blob("raw:tagged", *shrink_lens, out));
    EXPECT_EQ(out.try_get_i64(0, "worm"_hk), 25);
    EXPECT_EQ(read_stored_i64(engine, "raw:tagged", "worm"_hk), 25);

    // Unbound "n:" with test.Lock@1-tagged buffer: shrinking put_node succeeds unaffected
    ASSERT_NO_THROW(engine.put_node(202, tagged_bytes));
    lite3cpp::Buffer tagged_shrink(256);
    tagged_shrink.init_object();
    tagged_shrink.set_str(0, "__type"_hk, "test.Lock@1");
    tagged_shrink.set_i64(0, "__fp"_hk, static_cast<int64_t>(lock_type->type_fingerprint()));
    tagged_shrink.set_i64(0, "worm"_hk, 25);
    ASSERT_NO_THROW(
        engine.put_node(202, std::string(reinterpret_cast<const char*>(tagged_shrink.data()), tagged_shrink.size())));
    EXPECT_EQ(read_stored_i64(engine, KeyBuilder::node_key(202), "worm"_hk), 25);
}

TEST(L3KVGActiveObjects, LazyV1ToV2MigrationOnUpdate) {
    ScopedTempDir tmp("migrate");
    Engine engine(tmp.path.string());

    auto schema = default_active_schema();

    // Compile demo.Item@1: count >= 0
    ActiveTypeDef v1_def;
    v1_def.name = "demo.Item";
    v1_def.version = "1";
    v1_def.fields.push_back(FieldSpec{"count", kTypeInt64, true, {}, int64_t{0}, {}, {}, {}});
    {
        AstBuilder b;
        NodeId s = make_node(b, *schema, "lite3.lens.set")
                       .attr("key", Value::from_string("count"))
                       .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                  .attr("path", Value::from_string("initial"))
                                  .build())
                       .build();
        b.add_root(s);
        v1_def.constructor = ActiveMethodDef{"constructor", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""};
    }
    auto compiled_v1 = ActiveType::compile(v1_def);
    ASSERT_TRUE(compiled_v1.ok());
    auto type_v1 = compiled_v1.value();

    // Compile demo.Item@2: adds required tier in {"standard", "gold"}, transition guard count >= old.count,
    // migration lens from "1" setting tier = "standard", and v2 method `promote` incrementing count and setting tier = "gold".
    ActiveTypeDef v2_def = v1_def;
    v2_def.version = "2";
    v2_def.fields.push_back(FieldSpec{"tier", kTypeString, true, {"standard", "gold"}, {}, {}, {}, {}});
    {
        AstBuilder b;
        NodeId g = make_node(b, *schema, "core.cmp.gte")
                       .child(make_node(b, *schema, "lite3.active.new_get")
                                  .attr("path", Value::from_string("count"))
                                  .build())
                       .child(make_node(b, *schema, "lite3.active.old_get")
                                  .attr("path", Value::from_string("count"))
                                  .build())
                       .build();
        b.add_root(g);
        v2_def.transition_guards.emplace_back("count_monotonic", std::make_shared<AstModule>(b.build_mutable()));
    }
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId set_t = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("tier"))
                           .child(make_node(b, *schema, "core.literal.str")
                                      .attr("value", Value::from_string("standard"))
                                      .build())
                           .build();
        NodeId seq = make_node(b, *schema, "core.control.seq").child(c_all).child(set_t).build();
        b.add_root(seq);
        v2_def.migrations.emplace_back("1", std::make_shared<AstModule>(b.build_mutable()));
    }
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId add = make_node(b, *schema, "core.arith.add")
                         .child(make_node(b, *schema, "lite3.lens.get")
                                    .attr("path", Value::from_string("count"))
                                    .build())
                         .child(make_node(b, *schema, "core.literal.i64")
                                    .attr("value", Value::from_i64(1))
                                    .build())
                         .build();
        NodeId set_c = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("count"))
                           .child(add)
                           .build();
        NodeId set_t = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("tier"))
                           .child(make_node(b, *schema, "core.literal.str")
                                      .attr("value", Value::from_string("gold"))
                                      .build())
                           .build();
        NodeId seq = make_node(b, *schema, "core.control.seq").child(c_all).child(set_c).child(set_t).build();
        b.add_root(seq);
        v2_def.methods.push_back(ActiveMethodDef{"promote", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""});
    }
    auto compiled_v2 = ActiveType::compile(v2_def);
    ASSERT_TRUE(compiled_v2.ok());
    auto type_v2 = compiled_v2.value();

    // Register v1 in registry and create v1 object at "items:1" (resolved via buffer tag)
    ASSERT_TRUE(engine.active_type_registry().register_type(type_v1));

    EvalFrame frame;
    lite3cpp::Buffer args(128), v1_obj(256);
    args.init_object();
    args.set_i64(0, "initial"_hk, 5);
    ASSERT_TRUE(type_v1->create_object(v1_obj, frame, args.view(), /*stamp_type_tags=*/true).ok);
    ASSERT_EQ(v1_obj.try_get_str(0, "__type"_hk), "demo.Item@1");

    ASSERT_TRUE(engine.put_active("items:1", v1_obj.view()).ok);

    // Now bind "items:" to demo.Item@2 (with v1 still registered in active_type_registry!)
    engine.bind_active_type_prefix("items:", type_v2);

    // Verify precedence: bound prefix target version wins over older same-name buffer tag,
    // while unbound prefixes still resolve by buffer tag.
    auto resolved_bound = engine.resolve_active_type("items:1", v1_obj.view());
    ASSERT_NE(resolved_bound, nullptr);
    EXPECT_EQ(resolved_bound->qualified_name(), "demo.Item@2");

    auto resolved_unbound = engine.resolve_active_type("other:1", v1_obj.view());
    ASSERT_NE(resolved_unbound, nullptr);
    EXPECT_EQ(resolved_unbound->qualified_name(), "demo.Item@1");

    // Verify longest-prefix match
    auto lock_type = compile_lock_type();
    engine.bind_active_type_prefix("items:special:", lock_type);
    auto resolved_longest = engine.resolve_active_type("items:special:42");
    ASSERT_NE(resolved_longest, nullptr);
    EXPECT_EQ(resolved_longest->qualified_name(), "test.Lock@1");
    auto resolved_shorter = engine.resolve_active_type("items:1");
    ASSERT_NE(resolved_shorter, nullptr);
    EXPECT_EQ(resolved_shorter->qualified_name(), "demo.Item@2");

    // Invoke v2 method "promote" on v1-stored "items:1" -> triggers automatic v1 -> v2 migration + method + persist!
    lite3cpp::Buffer out(512);
    auto mr = engine.invoke_active_method("items:1", "promote", out);
    ASSERT_TRUE(mr.ok) << mr.check_name << ": " << mr.detail;
    EXPECT_EQ(out.try_get_i64(0, "count"_hk), 6);
    EXPECT_EQ(out.try_get_str(0, "tier"_hk), "gold");
    EXPECT_EQ(out.try_get_str(0, "__type"_hk), "demo.Item@2");
    EXPECT_EQ(out.try_get_i64(0, "__fp"_hk), static_cast<int64_t>(type_v2->type_fingerprint()));

    // Verify persisted record in store is now v2
    auto persisted = engine.get_store()->get_blob("items:1");
    ASSERT_NE(persisted, nullptr);
    auto pv = persisted->view();
    lite3cpp::BufferView pview(pv.data(), pv.size());
    EXPECT_EQ(pview.try_get_i64(0, "count"_hk), 6);
    EXPECT_EQ(pview.try_get_str(0, "tier"_hk), "gold");
    EXPECT_EQ(pview.try_get_str(0, "__type"_hk), "demo.Item@2");
    EXPECT_EQ(pview.try_get_i64(0, "__fp"_hk), static_cast<int64_t>(type_v2->type_fingerprint()));

    // Also test put_active overwriting a v1 record at "items:2" with a v2 record (lazy migration of old_view for guard)
    ASSERT_TRUE(engine.put_active("items:2", v1_obj.view(), type_v1).ok);
    lite3cpp::Buffer v2_bad(256);
    v2_bad.init_object();
    v2_bad.set_i64(0, "count"_hk, 2);  // < 5 -> violates count_monotonic after v1->v2 migration
    v2_bad.set_str(0, "tier"_hk, "standard");
    v2_bad.set_str(0, "__type"_hk, "demo.Item@2");
    auto bad_upd = engine.put_active("items:2", v2_bad.view());
    ASSERT_FALSE(bad_upd.ok);
    EXPECT_EQ(bad_upd.check_name, "count_monotonic");

    lite3cpp::Buffer v2_good(256);
    v2_good.init_object();
    v2_good.set_i64(0, "count"_hk, 10);
    v2_good.set_str(0, "tier"_hk, "gold");
    v2_good.set_str(0, "__type"_hk, "demo.Item@2");
    ASSERT_TRUE(engine.put_active("items:2", v2_good.view()).ok);
    EXPECT_EQ(read_stored_i64(engine, "items:2", "count"_hk), 10);
}

TEST(L3KVGActiveObjects, ConcurrentStripedLockTransitions) {
    ScopedTempDir tmp("concurrent");
    Engine engine(tmp.path.string());

    auto schema = default_active_schema();
    ActiveTypeDef def;
    def.name = "test.Counter";
    def.version = "1";
    def.fields.push_back(FieldSpec{"count", kTypeInt64, true, {}, int64_t{0}, {}, {}, {}});

    // Transition guard: new_get("count") == old_get("count") + 1
    {
        AstBuilder b;
        NodeId rhs = make_node(b, *schema, "core.arith.add")
                         .child(make_node(b, *schema, "lite3.active.old_get")
                                    .attr("path", Value::from_string("count"))
                                    .build())
                         .child(make_node(b, *schema, "core.literal.i64")
                                    .attr("value", Value::from_i64(1))
                                    .build())
                         .build();
        NodeId eq = make_node(b, *schema, "core.cmp.eq")
                        .child(make_node(b, *schema, "lite3.active.new_get")
                                   .attr("path", Value::from_string("count"))
                                   .build())
                        .child(rhs)
                        .build();
        b.add_root(eq);
        def.transition_guards.emplace_back("step_by_one", std::make_shared<AstModule>(b.build_mutable()));
    }

    // Method increment: copy_all + set("count", get("count") + 1)
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId sum = make_node(b, *schema, "core.arith.add")
                         .child(make_node(b, *schema, "lite3.lens.get")
                                    .attr("path", Value::from_string("count"))
                                    .build())
                         .child(make_node(b, *schema, "core.literal.i64")
                                    .attr("value", Value::from_i64(1))
                                    .build())
                         .build();
        NodeId set_c = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("count"))
                           .child(sum)
                           .build();
        NodeId seq = make_node(b, *schema, "core.control.seq").child(c_all).child(set_c).build();
        b.add_root(seq);
        def.methods.push_back(ActiveMethodDef{"increment", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""});
    }

    auto compiled = ActiveType::compile(def);
    ASSERT_TRUE(compiled.ok());
    engine.bind_active_type_prefix("counters:", compiled.value());

    lite3cpp::Buffer init_buf(128);
    init_buf.init_object();
    init_buf.set_i64(0, "count"_hk, 0);
    ASSERT_TRUE(engine.put_active("counters:shared", init_buf.view()).ok);

    constexpr int kThreads = 8;
    constexpr int kItersPerThread = 50;
    std::atomic<int> failures{0};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            lite3cpp::Buffer out(256);
            for (int i = 0; i < kItersPerThread; ++i) {
                auto res = engine.invoke_active_method("counters:shared", "increment", out);
                if (!res.ok) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }

    for (auto& w : workers) {
        w.join();
    }

    EXPECT_EQ(failures.load(), 0);
    EXPECT_EQ(read_stored_i64(engine, "counters:shared", "count"_hk), kThreads * kItersPerThread);
}

TEST(L3KVGActiveObjects, AclEnforcementAndWriteOnlyPrincipalCannotBypassGuards) {
    ScopedTempDir tmp("acl");
    Engine engine(tmp.path.string());

    auto lock_type = compile_lock_type();
    engine.bind_active_type_prefix("locks:", lock_type);

    constexpr uint32_t kWriteOnly = 1001;
    constexpr uint32_t kReadOnly = 1002;
    constexpr uint32_t kNoAccess = 1003;
    constexpr uint32_t kReadWrite = 1004;

    auto& creds = engine.get_store()->credentials();
    creds.set_acl(kWriteOnly, "locks:", l3kv::Permission::WRITE);
    creds.set_acl(kReadOnly, "locks:", l3kv::Permission::READ);
    creds.set_acl(kReadWrite, "locks:", l3kv::Permission::READ | l3kv::Permission::WRITE);

    lite3cpp::Buffer init_buf(128);
    init_buf.init_object();
    init_buf.set_i64(0, "worm"_hk, 100);
    ASSERT_TRUE(engine.put_active("locks:sec", init_buf.view()).ok);

    // Write-only principal attempting to shorten 100 -> 50 MUST still be blocked by transition guard
    lite3cpp::Buffer shorten_buf(128);
    shorten_buf.init_object();
    shorten_buf.set_i64(0, "worm"_hk, 50);
    auto wo_bad = engine.put_active("locks:sec", shorten_buf.view(), nullptr, kWriteOnly);
    ASSERT_FALSE(wo_bad.ok);
    EXPECT_EQ(wo_bad.check_name, "worm_monotonic");
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 100);

    // Write-only principal performing a valid transition 100 -> 200 succeeds
    lite3cpp::Buffer extend_buf(128);
    extend_buf.init_object();
    extend_buf.set_i64(0, "worm"_hk, 200);
    ASSERT_TRUE(engine.put_active("locks:sec", extend_buf.view(), nullptr, kWriteOnly).ok);
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 200);

    // Unauthorized and read-only principals fail closed BEFORE evaluating guards (no state leak, no mutation)
    auto none_res = engine.put_active("locks:sec", shorten_buf.view(), nullptr, kNoAccess);
    ASSERT_FALSE(none_res.ok);
    EXPECT_TRUE(none_res.check_name.empty());
    EXPECT_NE(none_res.detail.find("Unauthorized"), std::string::npos);

    auto ro_put = engine.put_active("locks:sec", shorten_buf.view(), nullptr, kReadOnly);
    ASSERT_FALSE(ro_put.ok);
    EXPECT_TRUE(ro_put.check_name.empty());
    EXPECT_NE(ro_put.detail.find("Unauthorized"), std::string::npos);
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 200);

    // invoke_active_method requires READ + WRITE; read-only and write-only both fail closed and clear out
    lite3cpp::Buffer ctx(128), out(256);
    ctx.init_object();
    ctx.set_i64(0, "target"_hk, 250);
    out.init_object();
    out.set_i64(0, "stale"_hk, 1);

    auto ro_inv = engine.invoke_active_method("locks:sec", "set_worm", out, nullptr, kReadOnly, ctx.view());
    ASSERT_FALSE(ro_inv.ok);
    EXPECT_EQ(out.size(), 0u);
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 200);

    out.init_object();
    out.set_i64(0, "stale"_hk, 1);
    auto wo_inv = engine.invoke_active_method("locks:sec", "set_worm", out, nullptr, kWriteOnly, ctx.view());
    ASSERT_FALSE(wo_inv.ok);
    EXPECT_EQ(out.size(), 0u);
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 200);

    // READ+WRITE principal succeeds on invoke_active_method
    ASSERT_TRUE(engine.invoke_active_method("locks:sec", "set_worm", out, nullptr, kReadWrite, ctx.view()).ok);
    EXPECT_EQ(out.try_get_i64(0, "worm"_hk), 250);
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 250);

    // Read-only principal calling transform_blob fails closed AND clears out when store_->put rejects
    auto extend_lens = compile_set_worm_lens(300);
    EXPECT_FALSE(engine.transform_blob("locks:sec", *extend_lens, out, kReadOnly));
    EXPECT_EQ(out.size(), 0u);
    EXPECT_EQ(read_stored_i64(engine, "locks:sec", "worm"_hk), 250);
}

TEST(L3KVGActiveObjects, MigrationEdgeCasesMalformedExistingBlobAndPrefixRebinding) {
    ScopedTempDir tmp("edges");
    Engine engine(tmp.path.string());

    auto schema = default_active_schema();

    // Compile demo.Item@1 and demo.Item@2 (with migration from "1"), plus demo.Item@3 (NO migration from "1")
    ActiveTypeDef v1_def;
    v1_def.name = "demo.Item";
    v1_def.version = "1";
    v1_def.fields.push_back(FieldSpec{"count", kTypeInt64, true, {}, int64_t{0}, {}, {}, {}});
    auto type_v1 = ActiveType::compile(v1_def).value();
    ASSERT_TRUE(engine.active_type_registry().register_type(type_v1));

    ActiveTypeDef v2_def = v1_def;
    v2_def.version = "2";
    v2_def.fields.push_back(FieldSpec{"tier", kTypeString, true, {"standard", "gold"}, {}, {}, {}, {}});
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId set_t = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("tier"))
                           .child(make_node(b, *schema, "core.literal.str")
                                      .attr("value", Value::from_string("standard"))
                                      .build())
                           .build();
        b.add_root(make_node(b, *schema, "core.control.seq").child(c_all).child(set_t).build());
        v2_def.migrations.emplace_back("1", std::make_shared<AstModule>(b.build_mutable()));
    }
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId set_t = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("tier"))
                           .child(make_node(b, *schema, "core.literal.str")
                                      .attr("value", Value::from_string("gold"))
                                      .build())
                           .build();
        b.add_root(make_node(b, *schema, "core.control.seq").child(c_all).child(set_t).build());
        v2_def.methods.push_back(ActiveMethodDef{"upgrade", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""});
    }
    auto type_v2 = ActiveType::compile(v2_def).value();

    ActiveTypeDef v3_def = v2_def;
    v3_def.version = "3";
    v3_def.migrations.clear();  // Intentionally NO migration from "1"
    auto type_v3 = ActiveType::compile(v3_def).value();

    // 1. "__fp"-only migration (unversioned "__type" + v1 "__fp") triggers lazy v1 -> v2 migration
    engine.bind_active_type_prefix("fpitems:", type_v2);
    lite3cpp::Buffer fp_only_v1(256);
    fp_only_v1.init_object();
    fp_only_v1.set_str(0, "__type"_hk, "demo.Item");  // Unversioned!
    fp_only_v1.set_i64(0, "__fp"_hk, static_cast<int64_t>(type_v1->type_fingerprint()));
    fp_only_v1.set_i64(0, "count"_hk, 7);
    engine.get_store()->put("fpitems:1",
                            std::string(reinterpret_cast<const char*>(fp_only_v1.data()), fp_only_v1.size()));

    lite3cpp::Buffer out(256);
    auto fp_mig_res = engine.invoke_active_method("fpitems:1", "upgrade", out);
    ASSERT_TRUE(fp_mig_res.ok) << fp_mig_res.check_name << ": " << fp_mig_res.detail;
    EXPECT_EQ(out.try_get_i64(0, "count"_hk), 7);
    EXPECT_EQ(out.try_get_str(0, "tier"_hk), "gold");
    EXPECT_EQ(out.try_get_str(0, "__type"_hk), "demo.Item@2");
    EXPECT_EQ(out.try_get_i64(0, "__fp"_hk), static_cast<int64_t>(type_v2->type_fingerprint()));

    // 2. Failed lazy migration (v1 -> v3 with no matching migration lens) fails closed
    engine.bind_active_type_prefix("nomig:", type_v3);
    lite3cpp::Buffer tagged_v1(256);
    tagged_v1.init_object();
    tagged_v1.set_str(0, "__type"_hk, "demo.Item@1");
    tagged_v1.set_i64(0, "__fp"_hk, static_cast<int64_t>(type_v1->type_fingerprint()));
    tagged_v1.set_i64(0, "count"_hk, 3);
    engine.get_store()->put("nomig:1",
                            std::string(reinterpret_cast<const char*>(tagged_v1.data()), tagged_v1.size()));

    auto nomig_inv = engine.invoke_active_method("nomig:1", "upgrade", out);
    ASSERT_FALSE(nomig_inv.ok);
    EXPECT_EQ(nomig_inv.error, ErrorCode::UnknownOp);
    EXPECT_EQ(out.size(), 0u);

    lite3cpp::Buffer v3_payload(256);
    v3_payload.init_object();
    v3_payload.set_i64(0, "count"_hk, 4);
    v3_payload.set_str(0, "tier"_hk, "gold");
    auto nomig_put = engine.put_active("nomig:1", v3_payload.view());
    ASSERT_FALSE(nomig_put.ok);
    EXPECT_EQ(nomig_put.error, ErrorCode::UnknownOp);
    EXPECT_EQ(read_stored_i64(engine, "nomig:1", "count"_hk), 3);

    // 3. Live malformed/short existing blob fails closed in put_active and put_node instead of bypassing guards
    auto lock_type = compile_lock_type();
    engine.bind_active_type_prefix("locks:", lock_type);
    engine.bind_active_type_prefix("n:", lock_type);

    engine.get_store()->put("locks:corrupt", std::string("bad"));  // 3 bytes < PackedNodeLayout
    lite3cpp::Buffer valid_lock(128);
    valid_lock.init_object();
    valid_lock.set_i64(0, "worm"_hk, 100);
    auto corrupt_put = engine.put_active("locks:corrupt", valid_lock.view());
    ASSERT_FALSE(corrupt_put.ok);
    EXPECT_EQ(corrupt_put.error, ErrorCode::WireDecodeError);
    auto raw_corrupt = engine.get_store()->get_blob("locks:corrupt");
    ASSERT_NE(raw_corrupt, nullptr);
    EXPECT_EQ(raw_corrupt->view().size(), 3u);

    const std::string corrupt_node_key(KeyBuilder::node_key(777));
    engine.get_store()->put(corrupt_node_key, std::string("bad"));
    EXPECT_THROW(
        engine.put_node(777, std::string(reinterpret_cast<const char*>(valid_lock.data()), valid_lock.size())),
        std::runtime_error);
    auto raw_corrupt_node = engine.get_store()->get_blob(corrupt_node_key);
    ASSERT_NE(raw_corrupt_node, nullptr);
    EXPECT_EQ(raw_corrupt_node->view().size(), 3u);

    // 4. Re-binding an already-bound prefix replaces cleanly without leaving duplicates
    engine.bind_active_type_prefix("rebind:", type_v1);
    ASSERT_NE(engine.resolve_active_type("rebind:x"), nullptr);
    EXPECT_EQ(engine.resolve_active_type("rebind:x")->qualified_name(), "demo.Item@1");

    engine.bind_active_type_prefix("rebind:", type_v2);
    ASSERT_NE(engine.resolve_active_type("rebind:x"), nullptr);
    EXPECT_EQ(engine.resolve_active_type("rebind:x")->qualified_name(), "demo.Item@2");

    EXPECT_TRUE(engine.unbind_active_type_prefix("rebind:"));
    EXPECT_EQ(engine.resolve_active_type("rebind:x"), nullptr);
    EXPECT_FALSE(engine.unbind_active_type_prefix("rebind:"));
}

TEST(L3KVGActiveObjects, ShardPushdownPredicateAndAggregationOverActiveComputedProperties) {
    ScopedTempDir tmp("pushdown_props");
    Engine engine(tmp.path.string());

    auto schema = default_active_schema();
    ActiveTypeDef def;
    def.name = "test.Branch";
    def.version = "1";
    def.fields.push_back(FieldSpec{"worm", kTypeInt64, true, {}, int64_t{0}, {}, {}, {}});

    // Property: is_worm_locked = get("worm") > ctx_get("now_us")
    {
        AstBuilder b;
        b.set_schema_fingerprint(schema->fingerprint());
        NodeId gt = make_node(b, *schema, "core.cmp.gt")
                        .child(make_node(b, *schema, "lite3.lens.get")
                                   .attr("path", Value::from_string("worm"))
                                   .build())
                        .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                   .attr("path", Value::from_string("now_us"))
                                   .build())
                        .build();
        b.add_root(gt);
        def.properties.emplace_back("is_worm_locked", std::make_shared<AstModule>(b.build_mutable()));
    }

    // Property: lock_state = ite(prop("is_worm_locked"), "locked", "unlocked")
    {
        AstBuilder b;
        b.set_schema_fingerprint(schema->fingerprint());
        NodeId ite = make_node(b, *schema, "core.logic.ite")
                         .child(make_node(b, *schema, "lite3.active.prop")
                                    .attr("name", Value::from_string("is_worm_locked"))
                                    .build())
                         .child(make_node(b, *schema, "core.literal.str")
                                    .attr("value", Value::from_string("locked"))
                                    .build())
                         .child(make_node(b, *schema, "core.literal.str")
                                    .attr("value", Value::from_string("unlocked"))
                                    .build())
                         .build();
        b.add_root(ite);
        def.properties.emplace_back("lock_state", std::make_shared<AstModule>(b.build_mutable()));
    }

    // Property: remaining_us = ite(prop("is_worm_locked"), get("worm") - ctx_get("now_us"), 0)
    {
        AstBuilder b;
        b.set_schema_fingerprint(schema->fingerprint());
        NodeId diff = make_node(b, *schema, "core.arith.sub")
                          .child(make_node(b, *schema, "lite3.lens.get")
                                     .attr("path", Value::from_string("worm"))
                                     .build())
                          .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                     .attr("path", Value::from_string("now_us"))
                                     .build())
                          .build();
        NodeId ite = make_node(b, *schema, "core.logic.ite")
                         .child(make_node(b, *schema, "lite3.active.prop")
                                    .attr("name", Value::from_string("is_worm_locked"))
                                    .build())
                         .child(diff)
                         .child(make_node(b, *schema, "core.literal.i64")
                                    .attr("value", Value::from_i64(0))
                                    .build())
                         .build();
        b.add_root(ite);
        def.properties.emplace_back("remaining_us", std::make_shared<AstModule>(b.build_mutable()));
    }

    auto compiled_type = ActiveType::compile(def);
    ASSERT_TRUE(compiled_type.ok());
    auto branch_type = compiled_type.value();
    engine.bind_active_type_prefix("branches:", branch_type);

    // Populate 20 branch records: worm = 0, 100, 200, ..., 1900
    for (int i = 0; i < 20; ++i) {
        lite3cpp::Buffer rec(128);
        rec.init_object();
        rec.set_i64(0, "worm"_hk, static_cast<int64_t>(i) * 100);
        std::string key = std::string("branches:") + (i < 10 ? "0" : "") + std::to_string(i);
        ASSERT_TRUE(engine.put_active(key, rec.view()).ok);
    }

    // Build predicate AST: lite3.active.prop("is_worm_locked")
    AstBuilder pb;
    pb.set_schema_fingerprint(schema->fingerprint());
    NodeId prop_ref = make_node(pb, *schema, "lite3.active.prop")
                          .attr("name", Value::from_string("is_worm_locked"))
                          .build();
    pb.add_root(prop_ref);
    AstModule pred_ast = pb.build_mutable();

    auto pred_res = CompiledShardPredicate::compile(pred_ast, nullptr, {}, branch_type.get());
    ASSERT_TRUE(pred_res.ok());
    auto pred = pred_res.value();

    // Also verify compile_lite3 and compile_json overloads accept active_type
    lite3cpp::Buffer pred_l3(256);
    ASSERT_TRUE(encode_lite3(pred_ast, *schema, pred_l3).ok());
    auto pred_l3_res = CompiledShardPredicate::compile_lite3(pred_l3, nullptr, {}, branch_type.get());
    ASSERT_TRUE(pred_l3_res.ok());

    auto pred_json_res = encode_json(pred_ast, *schema);
    ASSERT_TRUE(pred_json_res.ok());
    auto pred_from_json = CompiledShardPredicate::compile_json(pred_json_res.value(), nullptr, {}, branch_type.get());
    ASSERT_TRUE(pred_from_json.ok());

    lite3cpp::Buffer ctx(64);
    ctx.init_object();
    ctx.set_i64(0, "now_us"_hk, 500);

    // 1. pushdown_scan with active computed-property predicate: worm > 500 -> i = 6..19 (14 records)
    ShardScanRequest sreq;
    sreq.prefix = "branches:";
    sreq.limit = 100;
    sreq.predicate = pred;
    sreq.ctx = ctx.view();
    auto sres = engine.pushdown_scan(sreq);
    EXPECT_EQ(sres.records_scanned, 20u);
    EXPECT_EQ(sres.records_matched, 14u);
    ASSERT_EQ(sres.rows.size(), 14u);
    for (const auto& [k, buf] : sres.rows) {
        auto w = buf.try_get_i64(0, "worm"_hk);
        ASSERT_TRUE(w.has_value()) << k;
        EXPECT_GT(*w, 500) << k;
    }

    // 2. pushdown_aggregate across all 20 records: group by computed property "lock_state",
    //    aggregate COUNT(*) + SUM/MIN/MAX over computed property "remaining_us"
    ShardAggRequest areq;
    areq.prefix = "branches:";
    areq.active_type = branch_type;
    areq.group_by_property = "lock_state";
    areq.metrics.push_back(AggMetricSpec{"cnt", AggKind::Count, "", ""});
    areq.metrics.push_back(AggMetricSpec{"total_rem", AggKind::Sum, "", "remaining_us"});
    areq.metrics.push_back(AggMetricSpec{"min_rem", AggKind::Min, "", "remaining_us"});
    areq.metrics.push_back(AggMetricSpec{"max_rem", AggKind::Max, "", "remaining_us"});
    areq.ctx = ctx.view();

    auto ares = engine.pushdown_aggregate(areq);
    EXPECT_EQ(ares.records_scanned, 20u);
    EXPECT_EQ(ares.records_matched, 20u);
    ASSERT_EQ(ares.groups.size(), 2u);
    ASSERT_TRUE(ares.groups.count("locked") == 1u);
    ASSERT_TRUE(ares.groups.count("unlocked") == 1u);

    // Locked: i = 6..19 -> remaining_us = 100, 200, ..., 1400 -> sum = 10500
    EXPECT_DOUBLE_EQ(ares.groups["locked"]["cnt"], 14.0);
    EXPECT_DOUBLE_EQ(ares.groups["locked"]["total_rem"], 10500.0);
    EXPECT_DOUBLE_EQ(ares.groups["locked"]["min_rem"], 100.0);
    EXPECT_DOUBLE_EQ(ares.groups["locked"]["max_rem"], 1400.0);

    // Unlocked: i = 0..5 -> remaining_us = 0 -> sum = 0
    EXPECT_DOUBLE_EQ(ares.groups["unlocked"]["cnt"], 6.0);
    EXPECT_DOUBLE_EQ(ares.groups["unlocked"]["total_rem"], 0.0);
    EXPECT_DOUBLE_EQ(ares.groups["unlocked"]["min_rem"], 0.0);
    EXPECT_DOUBLE_EQ(ares.groups["unlocked"]["max_rem"], 0.0);

    // 3. pushdown_aggregate WITH predicate (only locked records) + AVG
    ShardAggRequest filtered_areq;
    filtered_areq.prefix = "branches:";
    filtered_areq.predicate = pred;
    filtered_areq.active_type = branch_type;
    filtered_areq.group_by_property = "lock_state";
    filtered_areq.metrics.push_back(AggMetricSpec{"cnt", AggKind::Count, "", ""});
    filtered_areq.metrics.push_back(AggMetricSpec{"total_rem", AggKind::Sum, "", "remaining_us"});
    filtered_areq.metrics.push_back(AggMetricSpec{"avg_rem", AggKind::Avg, "", "remaining_us"});
    filtered_areq.ctx = ctx.view();

    auto filtered_ares = engine.pushdown_aggregate(filtered_areq);
    EXPECT_EQ(filtered_ares.records_scanned, 20u);
    EXPECT_EQ(filtered_ares.records_matched, 14u);
    ASSERT_EQ(filtered_ares.groups.size(), 1u);
    EXPECT_DOUBLE_EQ(filtered_ares.groups["locked"]["cnt"], 14.0);
    EXPECT_DOUBLE_EQ(filtered_ares.groups["locked"]["total_rem"], 10500.0);
    EXPECT_DOUBLE_EQ(filtered_ares.groups["locked"]["avg_rem"], 750.0);

    // 4. Wire PUSHDOWN with active type, computed-property predicate, group_by_property, and metric property
    lite3cpp::Buffer wire_req(512);
    wire_req.init_object();
    wire_req.set_str(0, "mode"_hk, "aggregate");
    wire_req.set_str(0, "prefix"_hk, "branches:");
    wire_req.set_str(0, "type"_hk, "test.Branch@1");
    wire_req.set_str(0, "group_by_property"_hk, "lock_state");
    wire_req.set_bytes(0, "predicate_ast"_hk, std::as_bytes(std::span(pred_l3.data(), pred_l3.size())));
    wire_req.set_bytes(0, "ctx"_hk, std::as_bytes(std::span(ctx.data(), ctx.size())));
    size_t marr = wire_req.set_arr(0, "metrics"_hk);
    size_t m0 = wire_req.arr_append_obj(marr);
    wire_req.set_str(m0, "name"_hk, "total_rem");
    wire_req.set_str(m0, "kind"_hk, "sum");
    wire_req.set_str(m0, "property"_hk, "remaining_us");

    lite3cpp::Buffer wire_resp = execute_wire_pushdown(engine, wire_req.view());
    EXPECT_FALSE(wire_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(wire_resp.try_get_i64(0, "records_matched"_hk), 14);
    auto g_ofs = wire_resp.try_get_obj(0, "groups"_hk);
    ASSERT_TRUE(g_ofs.has_value());
    auto locked_ofs = wire_resp.try_get_obj(*g_ofs, "locked"_hk);
    ASSERT_TRUE(locked_ofs.has_value());
    EXPECT_DOUBLE_EQ(wire_resp.try_get_f64(*locked_ofs, "total_rem"_hk).value_or(-1.0), 10500.0);

    // 5. Fail-closed: computed property group_by or metric without active_type returns empty result
    ShardAggRequest missing_type_group;
    missing_type_group.prefix = "branches:";
    missing_type_group.group_by_property = "lock_state";
    missing_type_group.metrics.push_back(AggMetricSpec{"cnt", AggKind::Count, "", ""});
    auto r_no_type_group = engine.pushdown_aggregate(missing_type_group);
    EXPECT_TRUE(r_no_type_group.groups.empty());
    EXPECT_EQ(r_no_type_group.records_scanned, 0u);
    EXPECT_EQ(r_no_type_group.records_matched, 0u);

    ShardAggRequest missing_type_metric;
    missing_type_metric.prefix = "branches:";
    missing_type_metric.metrics.push_back(AggMetricSpec{"total_rem", AggKind::Sum, "", "remaining_us"});
    auto r_no_type_metric = engine.pushdown_aggregate(missing_type_metric);
    EXPECT_TRUE(r_no_type_metric.groups.empty());
    EXPECT_EQ(r_no_type_metric.records_scanned, 0u);
    EXPECT_EQ(r_no_type_metric.records_matched, 0u);

    // 6. Fail-closed: unknown computed property name in Engine::pushdown_aggregate and execute_wire_pushdown
    ShardAggRequest unk_group_prop;
    unk_group_prop.prefix = "branches:";
    unk_group_prop.active_type = branch_type;
    unk_group_prop.group_by_property = "no_such_prop";
    unk_group_prop.metrics.push_back(AggMetricSpec{"cnt", AggKind::Count, "", ""});
    auto r_unk_group = engine.pushdown_aggregate(unk_group_prop);
    EXPECT_TRUE(r_unk_group.groups.empty());
    EXPECT_EQ(r_unk_group.records_scanned, 0u);

    ShardAggRequest unk_metric_prop;
    unk_metric_prop.prefix = "branches:";
    unk_metric_prop.active_type = branch_type;
    unk_metric_prop.metrics.push_back(AggMetricSpec{"bad", AggKind::Sum, "", "no_such_metric_prop"});
    auto r_unk_metric = engine.pushdown_aggregate(unk_metric_prop);
    EXPECT_TRUE(r_unk_metric.groups.empty());
    EXPECT_EQ(r_unk_metric.records_scanned, 0u);

    lite3cpp::Buffer wire_unk_prop(256);
    wire_unk_prop.init_object();
    wire_unk_prop.set_str(0, "mode"_hk, "aggregate");
    wire_unk_prop.set_str(0, "prefix"_hk, "branches:");
    wire_unk_prop.set_str(0, "type"_hk, "test.Branch@1");
    wire_unk_prop.set_str(0, "group_by_property"_hk, "does_not_exist");
    auto wire_unk_resp = execute_wire_pushdown(engine, wire_unk_prop.view());
    EXPECT_EQ(wire_unk_resp.try_get_str(0, "error"_hk), "unknown_active_property");

    lite3cpp::Buffer wire_unk_metric(256);
    wire_unk_metric.init_object();
    wire_unk_metric.set_str(0, "mode"_hk, "aggregate");
    wire_unk_metric.set_str(0, "prefix"_hk, "branches:");
    wire_unk_metric.set_str(0, "type"_hk, "test.Branch@1");
    size_t um_arr = wire_unk_metric.set_arr(0, "metrics"_hk);
    size_t um0 = wire_unk_metric.arr_append_obj(um_arr);
    wire_unk_metric.set_str(um0, "name"_hk, "bad");
    wire_unk_metric.set_str(um0, "kind"_hk, "sum");
    wire_unk_metric.set_str(um0, "property"_hk, "missing_metric_prop");
    auto wire_unk_mresp = execute_wire_pushdown(engine, wire_unk_metric.view());
    EXPECT_EQ(wire_unk_mresp.try_get_str(0, "error"_hk), "unknown_active_property");

    // 7. Mismatched schema (default_lens_schema) + active_type rejected with SchemaFingerprintMismatch
    auto mismatched_res =
        CompiledShardPredicate::compile(pred_ast, default_lens_schema(), {}, branch_type.get());
    ASSERT_FALSE(mismatched_res.ok());
    ASSERT_FALSE(mismatched_res.diagnostics().empty());
    EXPECT_EQ(mismatched_res.diagnostics().front().code, ErrorCode::SchemaFingerprintMismatch);

    auto mismatched_json_res = CompiledShardPredicate::compile_json(
        pred_json_res.value(), default_lens_schema(), {}, branch_type.get());
    ASSERT_FALSE(mismatched_json_res.ok());
    ASSERT_FALSE(mismatched_json_res.diagnostics().empty());
    EXPECT_EQ(mismatched_json_res.diagnostics().front().code, ErrorCode::SchemaFingerprintMismatch);

    auto mismatched_l3_res = CompiledShardPredicate::compile_lite3(
        pred_l3, default_lens_schema(), {}, branch_type.get());
    ASSERT_FALSE(mismatched_l3_res.ok());
    ASSERT_FALSE(mismatched_l3_res.diagnostics().empty());
    EXPECT_EQ(mismatched_l3_res.diagnostics().front().code, ErrorCode::SchemaFingerprintMismatch);
}

TEST(L3KVGActiveObjects, WireActiveCallPutInvokeAndSelfCarryingEnvelope) {
    ScopedTempDir tmp("wire_active_call");
    Engine engine(tmp.path.string());

    auto schema = default_active_schema();
    auto compile_branch_type = [&](std::string_view type_name) -> std::shared_ptr<const ActiveType> {
        ActiveTypeDef def;
        def.name = std::string(type_name);
        def.version = "1";
        def.fields.push_back(FieldSpec{"worm", kTypeInt64, true, {}, int64_t{0}, {}, {}, {}});

        // Constructor: set("worm", ctx_get("initial_worm"))
        {
            AstBuilder b;
            NodeId s = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("worm"))
                           .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                      .attr("path", Value::from_string("initial_worm"))
                                      .build())
                           .build();
            b.add_root(s);
            def.constructor = ActiveMethodDef{"constructor", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""};
        }

        // Transition guard: worm_monotonic = new_get("worm") >= old_get("worm")
        {
            AstBuilder b;
            NodeId g = make_node(b, *schema, "core.cmp.gte")
                           .child(make_node(b, *schema, "lite3.active.new_get")
                                      .attr("path", Value::from_string("worm"))
                                      .build())
                           .child(make_node(b, *schema, "lite3.active.old_get")
                                      .attr("path", Value::from_string("worm"))
                                      .build())
                           .build();
            b.add_root(g);
            def.transition_guards.emplace_back("worm_monotonic", std::make_shared<AstModule>(b.build_mutable()));
        }

        // Method: extend_worm = copy_all; set("worm", ctx_get("new_worm_until_us"))
        {
            AstBuilder b;
            NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
            NodeId set_w = make_node(b, *schema, "lite3.lens.set")
                               .attr("key", Value::from_string("worm"))
                               .child(make_node(b, *schema, "lite3.lens.ctx_get")
                                          .attr("path", Value::from_string("new_worm_until_us"))
                                          .build())
                               .build();
            b.add_root(make_node(b, *schema, "core.control.seq").child(c_all).child(set_w).build());
            def.methods.push_back(ActiveMethodDef{"extend_worm", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""});
        }

        auto compiled = ActiveType::compile(def);
        EXPECT_TRUE(compiled.ok());
        return compiled.value();
    };

    // 1. Pack an ActiveEnvelope for wire.Branch@1 BEFORE registering it in engine.active_type_registry()
    auto branch_type = compile_branch_type("wire.Branch");
    ASSERT_EQ(engine.active_type_registry().find_by_name_version("wire.Branch@1"), nullptr);

    EvalFrame frame;
    lite3cpp::Buffer args(128), obj(256);
    args.init_object();
    args.set_i64(0, "initial_worm"_hk, 1000);
    ASSERT_TRUE(branch_type->create_object(obj, frame, args.view(), /*stamp_type_tags=*/true).ok);

    lite3cpp::Buffer packed_env(2048);
    ASSERT_TRUE(ActiveEnvelope::pack_single(*branch_type, obj.view(), packed_env).ok());

    // 2. Wire "put" with self-carrying ActiveEnvelope auto-registers type and stores object
    lite3cpp::Buffer put_req(packed_env.size() + 256);
    put_req.init_object();
    put_req.set_str(0, "op"_hk, "put");
    put_req.set_str(0, "key"_hk, "wire:1");
    put_req.set_bytes(0, "envelope"_hk, std::as_bytes(std::span(packed_env.data(), packed_env.size())));

    lite3cpp::Buffer put_resp = execute_wire_active_call(engine, put_req.view());
    EXPECT_FALSE(put_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(put_resp.try_get_i64(0, "worm"_hk), 1000);
    EXPECT_EQ(put_resp.size(), obj.size());
    EXPECT_NE(engine.active_type_registry().find_by_name_version("wire.Branch@1"), nullptr);
    EXPECT_EQ(read_stored_i64(engine, "wire:1", "worm"_hk), 1000);

    // 3. Wire "invoke" extend_worm 1000 -> 2000 succeeds and persists
    lite3cpp::Buffer ctx(128);
    ctx.init_object();
    ctx.set_i64(0, "new_worm_until_us"_hk, 2000);

    lite3cpp::Buffer inv_req(512);
    inv_req.init_object();
    inv_req.set_str(0, "op"_hk, "invoke");
    inv_req.set_str(0, "key"_hk, "wire:1");
    inv_req.set_str(0, "method"_hk, "extend_worm");
    inv_req.set_bytes(0, "ctx"_hk, std::as_bytes(std::span(ctx.data(), ctx.size())));

    lite3cpp::Buffer inv_resp = execute_wire_active_call(engine, inv_req.view());
    EXPECT_FALSE(inv_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(inv_resp.try_get_i64(0, "worm"_hk), 2000);
    EXPECT_EQ(read_stored_i64(engine, "wire:1", "worm"_hk), 2000);

    // 4. Wire "invoke" illegal shorten 2000 -> 500 returns structured error and leaves storage untouched
    lite3cpp::Buffer bad_ctx(128);
    bad_ctx.init_object();
    bad_ctx.set_i64(0, "new_worm_until_us"_hk, 500);

    lite3cpp::Buffer bad_inv_req(512);
    bad_inv_req.init_object();
    bad_inv_req.set_str(0, "op"_hk, "invoke");
    bad_inv_req.set_str(0, "key"_hk, "wire:1");
    bad_inv_req.set_str(0, "method"_hk, "extend_worm");
    bad_inv_req.set_bytes(0, "ctx"_hk, std::as_bytes(std::span(bad_ctx.data(), bad_ctx.size())));

    lite3cpp::Buffer bad_inv_resp = execute_wire_active_call(engine, bad_inv_req.view());
    EXPECT_TRUE(bad_inv_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(bad_inv_resp.try_get_str(0, "check_name"_hk), "worm_monotonic");
    EXPECT_TRUE(bad_inv_resp.try_get_str(0, "detail"_hk).has_value());
    EXPECT_EQ(read_stored_i64(engine, "wire:1", "worm"_hk), 2000);

    // 5. Wire "create" constructs and persists a new active object
    lite3cpp::Buffer create_ctx(128);
    create_ctx.init_object();
    create_ctx.set_i64(0, "initial_worm"_hk, 3000);

    lite3cpp::Buffer create_req(512);
    create_req.init_object();
    create_req.set_str(0, "op"_hk, "create");
    create_req.set_str(0, "key"_hk, "wire:created");
    create_req.set_str(0, "type"_hk, "wire.Branch@1");
    create_req.set_bytes(0, "ctx"_hk, std::as_bytes(std::span(create_ctx.data(), create_ctx.size())));

    lite3cpp::Buffer create_resp = execute_wire_active_call(engine, create_req.view());
    EXPECT_FALSE(create_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(create_resp.try_get_i64(0, "worm"_hk), 3000);
    EXPECT_EQ(read_stored_i64(engine, "wire:created", "worm"_hk), 3000);

    // 6. Tampered ActiveEnvelope fingerprint fails closed without polluting registry or storage
    auto tampered_type = compile_branch_type("wire.Tampered");
    ASSERT_EQ(engine.active_type_registry().find_by_name_version("wire.Tampered@1"), nullptr);

    lite3cpp::Buffer t_obj(256);
    ASSERT_TRUE(tampered_type->create_object(t_obj, frame, args.view(), /*stamp_type_tags=*/true).ok);
    lite3cpp::Buffer tampered_env(2048);
    ASSERT_TRUE(ActiveEnvelope::pack_single(*tampered_type, t_obj.view(), tampered_env).ok());
    const int64_t orig_fp = tampered_env.try_get_i64(0, "type_fp"_hk).value();
    tampered_env.set_i64(0, "type_fp"_hk, orig_fp ^ 0xFF);

    lite3cpp::Buffer t_req(tampered_env.size() + 256);
    t_req.init_object();
    t_req.set_str(0, "op"_hk, "put");
    t_req.set_str(0, "key"_hk, "wire:tampered");
    t_req.set_bytes(0, "envelope"_hk, std::as_bytes(std::span(tampered_env.data(), tampered_env.size())));

    lite3cpp::Buffer t_resp = execute_wire_active_call(engine, t_req.view());
    EXPECT_TRUE(t_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(engine.active_type_registry().find_by_name_version("wire.Tampered@1"), nullptr);
    EXPECT_EQ(engine.get_store()->get_blob("wire:tampered"), nullptr);

    // 7. Fail-closed checks: invalid buffer, unknown op, missing key/method/payload, unknown type, bound-prefix anti-spoof
    const uint8_t short_bytes[3] = {1, 2, 3};
    auto r_short = execute_wire_active_call(engine, lite3cpp::BufferView(short_bytes, 3));
    EXPECT_TRUE(r_short.try_get_str(0, "error"_hk).has_value());

    lite3cpp::Buffer bad_op(128);
    bad_op.init_object();
    bad_op.set_str(0, "op"_hk, "delete");
    bad_op.set_str(0, "key"_hk, "wire:1");
    EXPECT_TRUE(execute_wire_active_call(engine, bad_op.view()).try_get_str(0, "error"_hk).has_value());

    lite3cpp::Buffer no_key(128);
    no_key.init_object();
    no_key.set_str(0, "op"_hk, "invoke");
    no_key.set_str(0, "method"_hk, "extend_worm");
    EXPECT_TRUE(execute_wire_active_call(engine, no_key.view()).try_get_str(0, "error"_hk).has_value());

    lite3cpp::Buffer no_method(128);
    no_method.init_object();
    no_method.set_str(0, "op"_hk, "invoke");
    no_method.set_str(0, "key"_hk, "wire:1");
    EXPECT_TRUE(execute_wire_active_call(engine, no_method.view()).try_get_str(0, "error"_hk).has_value());

    lite3cpp::Buffer no_payload(128);
    no_payload.init_object();
    no_payload.set_str(0, "op"_hk, "put");
    no_payload.set_str(0, "key"_hk, "wire:2");
    EXPECT_TRUE(execute_wire_active_call(engine, no_payload.view()).try_get_str(0, "error"_hk).has_value());

    lite3cpp::Buffer unk_type(128);
    unk_type.init_object();
    unk_type.set_str(0, "op"_hk, "put");
    unk_type.set_str(0, "key"_hk, "wire:2");
    unk_type.set_str(0, "type"_hk, "does.NotExist@1");
    unk_type.set_bytes(0, "payload"_hk, std::as_bytes(std::span(obj.data(), obj.size())));
    EXPECT_TRUE(execute_wire_active_call(engine, unk_type.view()).try_get_str(0, "error"_hk).has_value());

    // Bound-prefix anti-spoofing over wire
    ActiveTypeDef permissive_def;
    permissive_def.name = "wire.Permissive";
    permissive_def.version = "1";
    auto permissive_type = ActiveType::compile(permissive_def).value();
    ASSERT_TRUE(engine.active_type_registry().register_type(permissive_type));
    engine.bind_active_type_prefix("strict:", branch_type);
    ASSERT_TRUE(engine.put_active("strict:1", obj.view()).ok);

    lite3cpp::Buffer shrink_obj(128);
    shrink_obj.init_object();
    shrink_obj.set_i64(0, "worm"_hk, 10);
    lite3cpp::Buffer spoof_req(512);
    spoof_req.init_object();
    spoof_req.set_str(0, "op"_hk, "put");
    spoof_req.set_str(0, "key"_hk, "strict:1");
    spoof_req.set_str(0, "type"_hk, "wire.Permissive@1");
    spoof_req.set_bytes(0, "payload"_hk, std::as_bytes(std::span(shrink_obj.data(), shrink_obj.size())));

    auto spoof_resp = execute_wire_active_call(engine, spoof_req.view());
    EXPECT_TRUE(spoof_resp.try_get_str(0, "error"_hk).has_value());
    EXPECT_EQ(read_stored_i64(engine, "strict:1", "worm"_hk), 1000);

    // 8. Forged same-name@version ActiveEnvelope (permissive rules, different type_fp) rejected with zero registry pollution
    ActiveTypeDef forged_def;
    forged_def.name = "wire.Branch";
    forged_def.version = "1";  // Collides with legitimate wire.Branch@1!
    auto forged_type = ActiveType::compile(forged_def).value();
    ASSERT_NE(forged_type->type_fingerprint(), branch_type->type_fingerprint());

    lite3cpp::Buffer forged_env(2048);
    ASSERT_TRUE(ActiveEnvelope::pack_single(*forged_type, shrink_obj.view(), forged_env).ok());

    lite3cpp::Buffer forged_req(forged_env.size() + 256);
    forged_req.init_object();
    forged_req.set_str(0, "op"_hk, "put");
    forged_req.set_str(0, "key"_hk, "wire:1");
    forged_req.set_bytes(0, "envelope"_hk, std::as_bytes(std::span(forged_env.data(), forged_env.size())));

    auto forged_resp = execute_wire_active_call(engine, forged_req.view());
    EXPECT_EQ(forged_resp.try_get_str(0, "error"_hk), "type_conflict");
    auto reg_branch = engine.active_type_registry().find_by_name_version("wire.Branch@1");
    ASSERT_NE(reg_branch, nullptr);
    EXPECT_EQ(reg_branch->type_fingerprint(), branch_type->type_fingerprint());
    EXPECT_NE(engine.active_type_registry().find_by_fingerprint(branch_type->type_fingerprint()), nullptr);
    EXPECT_EQ(engine.active_type_registry().find_by_fingerprint(forged_type->type_fingerprint()), nullptr);
    EXPECT_EQ(read_stored_i64(engine, "wire:1", "worm"_hk), 2000);

    // 9. Spoofed different-type ActiveEnvelope targeting bound prefix rejected with ZERO registry pollution
    ActiveTypeDef evil_def;
    evil_def.name = "wire.EvilBypass";
    evil_def.version = "1";
    auto evil_type = ActiveType::compile(evil_def).value();
    ASSERT_EQ(engine.active_type_registry().find_by_name_version("wire.EvilBypass@1"), nullptr);

    lite3cpp::Buffer evil_env(2048);
    ASSERT_TRUE(ActiveEnvelope::pack_single(*evil_type, shrink_obj.view(), evil_env).ok());

    lite3cpp::Buffer evil_req(evil_env.size() + 256);
    evil_req.init_object();
    evil_req.set_str(0, "op"_hk, "put");
    evil_req.set_str(0, "key"_hk, "strict:1");
    evil_req.set_bytes(0, "envelope"_hk, std::as_bytes(std::span(evil_env.data(), evil_env.size())));

    auto evil_resp = execute_wire_active_call(engine, evil_req.view());
    EXPECT_EQ(evil_resp.try_get_str(0, "error"_hk), "type_mismatch");
    EXPECT_EQ(engine.active_type_registry().find_by_name_version("wire.EvilBypass@1"), nullptr);
    EXPECT_EQ(engine.active_type_registry().find_by_fingerprint(evil_type->type_fingerprint()), nullptr);
    EXPECT_EQ(read_stored_i64(engine, "strict:1", "worm"_hk), 1000);

    // 10. Unauthorized / read-only caller sending self-carrying ActiveEnvelope fails closed without polluting registry
    constexpr uint32_t kReadOnlyPrincipal = 2001;
    constexpr uint32_t kWriterPrincipal = 2002;
    auto& creds = engine.get_store()->credentials();
    creds.set_acl(kReadOnlyPrincipal, "wire:", l3kv::Permission::READ);
    creds.set_acl(kWriterPrincipal, "wire:", l3kv::Permission::READ | l3kv::Permission::WRITE);

    ActiveTypeDef unauth_def;
    unauth_def.name = "wire.UnauthType";
    unauth_def.version = "1";
    auto unauth_type = ActiveType::compile(unauth_def).value();
    lite3cpp::Buffer unauth_env(2048);
    ASSERT_TRUE(ActiveEnvelope::pack_single(*unauth_type, shrink_obj.view(), unauth_env).ok());

    lite3cpp::Buffer unauth_req(unauth_env.size() + 256);
    unauth_req.init_object();
    unauth_req.set_str(0, "op"_hk, "put");
    unauth_req.set_str(0, "key"_hk, "wire:unauth");
    unauth_req.set_bytes(0, "envelope"_hk, std::as_bytes(std::span(unauth_env.data(), unauth_env.size())));

    auto unauth_resp = execute_wire_active_call(engine, unauth_req.view(), kReadOnlyPrincipal);
    EXPECT_EQ(unauth_resp.try_get_str(0, "error"_hk), "unauthorized");
    EXPECT_EQ(engine.active_type_registry().find_by_name_version("wire.UnauthType@1"), nullptr);
    EXPECT_EQ(engine.get_store()->get_blob("wire:unauth"), nullptr);

    // Non-admin writer cannot hijack an existing family by registering a new version (wire.Branch@2)
    ActiveTypeDef hijack_v2_def;
    hijack_v2_def.name = "wire.Branch";
    hijack_v2_def.version = "2";
    auto hijack_v2_type = ActiveType::compile(hijack_v2_def).value();
    lite3cpp::Buffer hijack_v2_env(2048);
    ASSERT_TRUE(ActiveEnvelope::pack_single(*hijack_v2_type, shrink_obj.view(), hijack_v2_env).ok());

    lite3cpp::Buffer hijack_v2_req(hijack_v2_env.size() + 256);
    hijack_v2_req.init_object();
    hijack_v2_req.set_str(0, "op"_hk, "put");
    hijack_v2_req.set_str(0, "key"_hk, "wire:hijack");
    hijack_v2_req.set_bytes(0, "envelope"_hk, std::as_bytes(std::span(hijack_v2_env.data(), hijack_v2_env.size())));

    auto hijack_v2_resp = execute_wire_active_call(engine, hijack_v2_req.view(), kWriterPrincipal);
    EXPECT_EQ(hijack_v2_resp.try_get_str(0, "error"_hk), "unauthorized");
    EXPECT_EQ(engine.active_type_registry().find_by_name_version("wire.Branch@2"), nullptr);
    EXPECT_EQ(engine.get_store()->get_blob("wire:hijack"), nullptr);

    // 11. Unbound active object ("wire:1") rejects ACTIVE_CALL "put" & "invoke" type override with wire.Permissive@1
    ActiveTypeDef perm_method_def;
    perm_method_def.name = "wire.PermissiveMethod";
    perm_method_def.version = "1";
    {
        AstBuilder b;
        NodeId c_all = make_node(b, *schema, "lite3.lens.copy_all").build();
        NodeId set_w = make_node(b, *schema, "lite3.lens.set")
                           .attr("key", Value::from_string("worm"))
                           .child(make_node(b, *schema, "core.literal.i64")
                                      .attr("value", Value::from_i64(1))
                                      .build())
                           .build();
        b.add_root(make_node(b, *schema, "core.control.seq").child(c_all).child(set_w).build());
        perm_method_def.methods.push_back(
            ActiveMethodDef{"extend_worm", nullptr, std::make_shared<AstModule>(b.build_mutable()), ""});
    }
    auto perm_method_type = ActiveType::compile(perm_method_def).value();
    ASSERT_TRUE(engine.active_type_registry().register_type(perm_method_type));

    lite3cpp::Buffer unbound_put_override(512);
    unbound_put_override.init_object();
    unbound_put_override.set_str(0, "op"_hk, "put");
    unbound_put_override.set_str(0, "key"_hk, "wire:1");
    unbound_put_override.set_str(0, "type"_hk, "wire.Permissive@1");
    unbound_put_override.set_bytes(0, "payload"_hk, std::as_bytes(std::span(shrink_obj.data(), shrink_obj.size())));

    auto unbound_put_resp = execute_wire_active_call(engine, unbound_put_override.view());
    EXPECT_EQ(unbound_put_resp.try_get_str(0, "error"_hk), "type_mismatch");
    EXPECT_EQ(read_stored_i64(engine, "wire:1", "worm"_hk), 2000);

    lite3cpp::Buffer unbound_inv_override(512);
    unbound_inv_override.init_object();
    unbound_inv_override.set_str(0, "op"_hk, "invoke");
    unbound_inv_override.set_str(0, "key"_hk, "wire:1");
    unbound_inv_override.set_str(0, "method"_hk, "extend_worm");
    unbound_inv_override.set_str(0, "type"_hk, "wire.PermissiveMethod@1");

    auto unbound_inv_resp = execute_wire_active_call(engine, unbound_inv_override.view());
    EXPECT_EQ(unbound_inv_resp.try_get_str(0, "error"_hk), "type_mismatch");
    EXPECT_EQ(read_stored_i64(engine, "wire:1", "worm"_hk), 2000);
}

}  // namespace
