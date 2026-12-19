#include "L3KVG/Engine.hpp"
#include "L3KVG/KeyBuilder.hpp"
#include "L3KVG/Node.hpp"
#include "L3KVG/Query.hpp"

#include "dendron/ast.hpp"
#include "dendron/codec_lite3.hpp"
#include "dendron/lens_lite3.hpp"

#include "buffer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

using namespace dendron;
using namespace l3kvg;
using namespace lite3cpp::literals;

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view tag) {
        static std::atomic<uint64_t> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("l3kvg_lens_" + std::string(tag) + "_" +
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

/// Projects wide vertex payload to {name, role, caller_uid: ctx_get("principal_id")},
/// dropping large blobs & PII.
AstModule build_vertex_projection_lens(const Schema& schema) {
    AstBuilder b;
    const NodeId n_name = make_node(b, schema, "lite3.lens.copy_field")
                              .attr("src", Value::from_string("name"))
                              .build();
    const NodeId n_role = make_node(b, schema, "lite3.lens.copy_field")
                              .attr("src", Value::from_string("role"))
                              .build();
    const NodeId n_pid = make_node(b, schema, "lite3.lens.ctx_get")
                             .attr("path", Value::from_string("principal_id"))
                             .build();
    const NodeId n_set_pid = make_node(b, schema, "lite3.lens.set")
                                 .attr("key", Value::from_string("caller_uid"))
                                 .child(n_pid)
                                 .build();
    const NodeId root = make_node(b, schema, "core.control.seq")
                            .child(n_name)
                            .child(n_role)
                            .child(n_set_pid)
                            .build();
    b.add_root(root);
    return b.build_mutable();
}

/// Schema migration + atomic increment lens:
///   copy_all
///   rename("legacy_title", "title")
///   set("version", get("version") + 1)
///   set_if_missing("migrated", true)
AstModule build_atomic_migrate_lens(const Schema& schema) {
    AstBuilder b;
    const NodeId n_copy = make_node(b, schema, "lite3.lens.copy_all").build();
    const NodeId n_rename = make_node(b, schema, "lite3.lens.rename")
                                .attr("from", Value::from_string("legacy_title"))
                                .attr("to", Value::from_string("title"))
                                .build();
    const NodeId n_ver = make_node(b, schema, "lite3.lens.get")
                             .attr("path", Value::from_string("version"))
                             .build();
    const NodeId n_one = make_node(b, schema, "core.literal.i64")
                             .attr("value", Value::from_i64(1))
                             .build();
    const NodeId n_inc = make_node(b, schema, "core.arith.add")
                             .child(n_ver)
                             .child(n_one)
                             .build();
    const NodeId n_set_ver = make_node(b, schema, "lite3.lens.set")
                                 .attr("key", Value::from_string("version"))
                                 .child(n_inc)
                                 .build();
    const NodeId n_true = make_node(b, schema, "core.literal.bool")
                              .attr("value", Value::from_bool(true))
                              .build();
    const NodeId n_set_mig = make_node(b, schema, "lite3.lens.set_if_missing")
                                 .attr("key", Value::from_string("migrated"))
                                 .child(n_true)
                                 .build();
    const NodeId root = make_node(b, schema, "core.control.seq")
                            .child(n_copy)
                            .child(n_rename)
                            .child(n_set_ver)
                            .child(n_set_mig)
                            .build();
    b.add_root(root);
    return b.build_mutable();
}

lite3cpp::Buffer make_wide_vertex_buf(std::string_view name, std::string_view role) {
    lite3cpp::Buffer buf(1024);
    buf.init_object();
    buf.set_str(0, "name"_hk, name);
    buf.set_str(0, "role"_hk, role);
    buf.set_str(0, "ssn"_hk, "123-45-6789");
    buf.set_str(0, "bio"_hk, std::string(300, 'X'));
    return buf;
}

TEST(L3KVGLens, ServerSideQueryProjectionSlashesWireSize) {
    ScopedTempDir tmp("proj");
    Engine engine(tmp.path.string());

    auto wide1 = make_wide_vertex_buf("alice", "researcher");
    auto wide2 = make_wide_vertex_buf("bob", "analyst");
    engine.put_node(101, std::string(reinterpret_cast<const char*>(wide1.data()), wide1.size()));
    engine.put_node(102, std::string(reinterpret_cast<const char*>(wide2.data()), wide2.size()));
    engine.add_edge(101, "COLLABS", 1.0, 102);

    auto schema = default_lens_schema();
    AstModule proj_ast = build_vertex_projection_lens(*schema);
    auto compiled = CompiledLens::compile(proj_ast, schema);
    ASSERT_TRUE(compiled.ok());

    lite3cpp::Buffer wire_arr = engine.query()
                                    .match_id(101, "a")
                                    .out("COLLABS")
                                    .as("b")
                                    .with_lens(compiled.value(), "b")
                                    .execute_to_buffer();

    const lite3cpp::BufferView arr_view = wire_arr.view();
    ASSERT_EQ(arr_view.arr_size(0), 1u);
    auto elem_bytes = arr_view.arr_try_get_bytes(0, 0);
    ASSERT_TRUE(elem_bytes.has_value());
    EXPECT_LT(elem_bytes->size(), wide2.size());

    auto proj_buf = lite3cpp::Buffer::from_view(
        reinterpret_cast<const uint8_t*>(elem_bytes->data()), elem_bytes->size());
    EXPECT_EQ(proj_buf.try_get_str(0, "name"_hk), "bob");
    EXPECT_EQ(proj_buf.try_get_str(0, "role"_hk), "analyst");
    EXPECT_EQ(proj_buf.try_get_i64(0, "caller_uid"_hk), static_cast<int64_t>(INTERNAL_UID));
    EXPECT_FALSE(proj_buf.try_get_str(0, "ssn"_hk).has_value());
    EXPECT_FALSE(proj_buf.try_get_str(0, "bio"_hk).has_value());

    // Also verify custom lens_ctx override (e.g. caller_uid = 42).
    lite3cpp::Buffer custom_ctx(128);
    custom_ctx.init_object();
    custom_ctx.set_i64(0, "principal_id"_hk, 42);
    lite3cpp::Buffer wire_arr2 = engine.query()
                                     .match_id(101, "a")
                                     .out("COLLABS")
                                     .as("b")
                                     .with_lens(compiled.value(), "b")
                                     .execute_projected_to_buffer("b", custom_ctx.view());
    ASSERT_EQ(wire_arr2.view().arr_size(0), 1u);
    auto elem2 = wire_arr2.view().arr_try_get_bytes(0, 0);
    ASSERT_TRUE(elem2.has_value());
    auto proj_buf2 = lite3cpp::Buffer::from_view(
        reinterpret_cast<const uint8_t*>(elem2->data()), elem2->size());
    EXPECT_EQ(proj_buf2.try_get_i64(0, "caller_uid"_hk), 42);
}

TEST(L3KVGLens, FederatedResumeWithBinaryLensAstAndFailClosed) {
    ScopedTempDir tmp("resume");
    Engine engine(tmp.path.string());

    auto wide1 = make_wide_vertex_buf("carol", "pi");
    engine.put_node(201, std::string(reinterpret_cast<const char*>(wide1.data()), wide1.size()));

    auto schema = default_lens_schema();
    AstModule proj_ast = build_vertex_projection_lens(*schema);
    lite3cpp::Buffer lens_bin;
    ASSERT_TRUE(encode_lite3(proj_ast, *schema, lens_bin).ok());

    // Build a wire query buffer just like ZeroMQ "R" sends.
    lite3cpp::Buffer qbuf(1024);
    qbuf.init_object();
    qbuf.set_str(0, "root_alias"_hk, "a");
    qbuf.set_i64(0, "principal_id"_hk, static_cast<int64_t>(INTERNAL_UID));
    qbuf.set_str(0, "lens_target_alias"_hk, "a");
    qbuf.set_bytes(0, "lens_ast"_hk,
                   std::span<const std::byte>(
                       reinterpret_cast<const std::byte*>(lens_bin.data()), lens_bin.size()));

    lite3cpp::Buffer resp = engine.query()
                                .resume({201}, qbuf)
                                .execute_to_buffer();
    ASSERT_EQ(resp.view().arr_size(0), 1u);
    auto bytes0 = resp.view().arr_try_get_bytes(0, 0);
    ASSERT_TRUE(bytes0.has_value());
    auto proj = lite3cpp::Buffer::from_view(
        reinterpret_cast<const uint8_t*>(bytes0->data()), bytes0->size());
    EXPECT_EQ(proj.try_get_str(0, "name"_hk), "carol");
    EXPECT_EQ(proj.try_get_i64(0, "caller_uid"_hk), static_cast<int64_t>(INTERNAL_UID));
    EXPECT_FALSE(proj.try_get_str(0, "ssn"_hk).has_value());

    // Fail-closed: corrupt lens JSON in query_buf must return 0 rows (never unredacted).
    lite3cpp::Buffer bad_qbuf(256);
    bad_qbuf.init_object();
    bad_qbuf.set_str(0, "root_alias"_hk, "a");
    bad_qbuf.set_str(0, "lens_ast"_hk, "{not valid lens}");
    lite3cpp::Buffer bad_resp = engine.query()
                                    .resume({201}, bad_qbuf)
                                    .execute_to_buffer();
    EXPECT_EQ(bad_resp.view().arr_size(0), 0u);
}

TEST(L3KVGLens, AtomicTransformBlobMigratesAndInvalidatesCache) {
    ScopedTempDir tmp("xform");
    Engine engine(tmp.path.string());

    lite3cpp::Buffer init_buf(256);
    init_buf.init_object();
    init_buf.set_str(0, "legacy_title"_hk, "Dataset Alpha");
    init_buf.set_i64(0, "version"_hk, 1);
    engine.put_node(301, std::string(reinterpret_cast<const char*>(init_buf.data()), init_buf.size()));

    // Prime the node cache.
    auto cached = engine.get_node(301);
    ASSERT_NE(cached, nullptr);
    EXPECT_EQ(cached->get_attribute<std::string>("legacy_title"), "Dataset Alpha");

    auto schema = default_lens_schema();
    auto compiled = CompiledLens::compile(build_atomic_migrate_lens(*schema), schema);
    ASSERT_TRUE(compiled.ok());

    const std::string node_key(KeyBuilder::node_key(301));
    lite3cpp::Buffer out(512);
    ASSERT_TRUE(engine.transform_blob(node_key, *compiled.value(), out));
    EXPECT_EQ(out.try_get_str(0, "title"_hk), "Dataset Alpha");
    EXPECT_FALSE(out.try_get_str(0, "legacy_title"_hk).has_value());
    EXPECT_EQ(out.try_get_i64(0, "version"_hk), 2);
    EXPECT_EQ(out.try_get_bool(0, "migrated"_hk), true);

    // Cache was invalidated -> fresh get_node sees migrated fields.
    auto reloaded = engine.get_node(301);
    ASSERT_NE(reloaded, nullptr);
    EXPECT_EQ(reloaded->get_attribute<std::string>("title"), "Dataset Alpha");
    EXPECT_EQ(reloaded->get_attribute<int64_t>("version"), 2);
    EXPECT_TRUE(reloaded->get_attribute<bool>("migrated"));

    // Missing key fails cleanly without mutating.
    EXPECT_FALSE(engine.transform_blob("n:{999999}", *compiled.value(), out));
    EXPECT_EQ(out.size(), 0u);
}

} // namespace
