#include "L3KVG/Engine.hpp"
#include "L3KVG/KeyBuilder.hpp"
#include "L3KVG/Node.hpp"

#include "dendron/active_lite3.hpp"
#include "dendron/ast.hpp"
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

}  // namespace
