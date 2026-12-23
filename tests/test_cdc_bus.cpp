#include <gtest/gtest.h>
#include "L3KVG/Engine.hpp"
#include "L3KVG/MutationBatch.hpp"

#include <zmq.hpp>
#include <zmq_addon.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

using namespace l3kvg;
using namespace lite3cpp::literals;

namespace {

struct RecvGraphEvent {
    std::string topic;
    lite3cpp::Buffer env;
};

bool recv_graph_event(zmq::socket_t& sub, RecvGraphEvent& out, int timeout_ms = 2000) {
    sub.set(zmq::sockopt::rcvtimeo, timeout_ms);
    std::vector<zmq::message_t> frames;
    auto res = zmq::recv_multipart(sub, std::back_inserter(frames));
    if (!res || frames.size() != 2) {
        return false;
    }
    out.topic.assign(static_cast<const char*>(frames[0].data()), frames[0].size());
    out.env = lite3cpp::Buffer(static_cast<const uint8_t*>(frames[1].data()), frames[1].size());
    return true;
}

} // namespace

TEST(L3KVGCdcBusTest, PublishesNodesEdgesBatchAndPrefixFilters) {
    const std::string db_dir = "/tmp/test_l3kvg_cdc_bus_db";
    std::error_code ec;
    std::filesystem::remove_all(db_dir, ec);

    Settings settings;
    settings.node_id = 7;
    settings.cdc_pub_endpoint = "tcp://127.0.0.1:0";

    Engine engine(db_dir, 7, nullptr, 2, settings);
    ASSERT_TRUE(engine.is_cdc_enabled());
    ASSERT_NE(engine.cdc_bus(), nullptr);
    const std::string ep = engine.cdc_bus()->bound_endpoint();
    ASSERT_FALSE(ep.empty());

    zmq::context_t ctx(1);
    zmq::socket_t sub_all(ctx, zmq::socket_type::sub);
    sub_all.connect(ep);
    sub_all.set(zmq::sockopt::subscribe, "graph.");

    zmq::socket_t sub_calls(ctx, zmq::socket_type::sub);
    sub_calls.connect(ep);
    sub_calls.set(zmq::sockopt::subscribe, "graph.edge.put.CALLS.");

    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // 1. Node puts
    engine.put_node(101, R"({"kind":"Fn","name":"parse_header","verified":true})");
    engine.put_node(202, R"({"kind":"Fn","name":"verify_crc","verified":true})");

    // 2. Edge put + del
    engine.add_edge(101, "CALLS", 1.0, 202, R"({"site":"line:42"})");
    engine.del_edge(101, "CALLS", 1.0, 202);

    // 3. System / workspace KV put
    engine.put_system_key("telos:blackboard:task1", R"({"owner":"implementer","state":"done"})");

    // 4. MutationBatch (node + edge)
    MutationBatch mb;
    mb.put_node(303, R"({"kind":"Module","name":"morphe_btree_fast"})");
    mb.add_edge(303, "CALLS", 2.5, 101);
    ASSERT_TRUE(engine.apply_batch(mb.get_buffer()));

    // 5. Node delete (cascades edge delete + node delete)
    engine.del_node(303);

    // Expect 9 events:
    //  1: node_put 101
    //  2: node_put 202
    //  3: edge_put CALLS 101->202
    //  4: edge_del CALLS 101->202
    //  5: kv_put telos:blackboard:task1
    //  6: node_put 303 (batch)
    //  7: edge_put CALLS 303->101 (batch)
    //  8: edge_del CALLS 303->101 (cascade on del_node)
    //  9: node_del 303
    std::vector<RecvGraphEvent> events;
    for (int i = 0; i < 9; ++i) {
        RecvGraphEvent ev;
        ASSERT_TRUE(recv_graph_event(sub_all, ev)) << "Missing event #" << i;
        events.push_back(std::move(ev));
    }

    int64_t prev_seq = 0;
    for (const auto& ev : events) {
        auto v = ev.env.try_get_i64(0, "v"_hk);
        auto seq = ev.env.try_get_i64(0, "seq"_hk);
        auto hlc_wall = ev.env.try_get_i64(0, "hlc_wall"_hk);
        auto hlc_node = ev.env.try_get_i64(0, "hlc_node"_hk);
        ASSERT_TRUE(v.has_value());
        EXPECT_EQ(*v, 1);
        ASSERT_TRUE(seq.has_value());
        EXPECT_GT(*seq, prev_seq);
        ASSERT_TRUE(hlc_wall.has_value());
        EXPECT_GT(*hlc_wall, 0);
        ASSERT_TRUE(hlc_node.has_value());
        EXPECT_EQ(*hlc_node, 7);
        prev_seq = *seq;
    }

    EXPECT_EQ(events[0].topic, "graph.node.put.0000000000000065");
    EXPECT_EQ(events[0].env.try_get_str(0, "op"_hk), "node_put");
    EXPECT_EQ(events[0].env.try_get_i64(0, "node_id"_hk), 101);
    auto p0 = events[0].env.try_get_bytes(0, "payload"_hk);
    ASSERT_TRUE(p0.has_value());
    lite3cpp::BufferView node_view(reinterpret_cast<const uint8_t*>(p0->data()), p0->size());
    EXPECT_EQ(node_view.try_get_str(0, "name"_hk), "parse_header");

    EXPECT_EQ(events[2].topic, "graph.edge.put.CALLS.0000000000000065");
    EXPECT_EQ(events[2].env.try_get_str(0, "label"_hk), "CALLS");
    EXPECT_EQ(events[2].env.try_get_i64(0, "dst_id"_hk), 202);

    EXPECT_EQ(events[3].topic, "graph.edge.del.CALLS.0000000000000065");
    EXPECT_EQ(events[4].topic, "graph.kv.put.telos:blackboard:task1");
    EXPECT_EQ(events[5].topic, "graph.node.put.000000000000012f");
    EXPECT_EQ(events[6].topic, "graph.edge.put.CALLS.000000000000012f");
    EXPECT_EQ(events[7].topic, "graph.edge.del.CALLS.000000000000012f");
    EXPECT_EQ(events[8].topic, "graph.node.del.000000000000012f");

    // Prefix-filtered subscriber should see ONLY the 2 CALLS edge_put events!
    RecvGraphEvent c1, c2;
    ASSERT_TRUE(recv_graph_event(sub_calls, c1));
    ASSERT_TRUE(recv_graph_event(sub_calls, c2));
    EXPECT_EQ(c1.env.try_get_i64(0, "src_id"_hk), 101);
    EXPECT_EQ(c2.env.try_get_i64(0, "src_id"_hk), 303);

    EXPECT_GE(engine.cdc_bus()->published_count(), 9u);
    EXPECT_EQ(engine.cdc_bus()->dropped_count(), 0u);

    engine.disable_cdc();
    EXPECT_FALSE(engine.is_cdc_enabled());
    std::filesystem::remove_all(db_dir, ec);
}

TEST(L3KVGCdcBusTest, ConnectModePublishesToBoundCollectorSub) {
    zmq::context_t ctx(1);
    zmq::socket_t sub(ctx, zmq::socket_type::sub);
    sub.set(zmq::sockopt::subscribe, "graph.");
    sub.bind("tcp://127.0.0.1:0");
    const std::string collector_ep = sub.get(zmq::sockopt::last_endpoint);

    RecvGraphEvent got;
    bool received = false;
    std::thread collector([&]() {
        received = recv_graph_event(sub, got, 2000);
    });

    {
        CdcBus bus;
        ASSERT_TRUE(bus.start("connect:" + collector_ep));
        EXPECT_EQ(bus.bound_endpoint(), collector_ep);

        GraphCdcEvent ev;
        ev.op = GraphCdcOp::KV_PUT;
        ev.hlc = HLCTimestamp{1700000000000ULL, 1, 9};
        ev.key = "telos:z3:result:morphe_hash";
        ev.payload = R"({"nodeId":"mod:morphe_hash","status":"verified","vcs_passed":14})";
        bus.publish(std::move(ev));
        bus.stop();
        EXPECT_EQ(bus.published_count(), 1u);
    }

    collector.join();
    ASSERT_TRUE(received);
    EXPECT_EQ(got.topic, "graph.kv.put.telos:z3:result:morphe_hash");
    EXPECT_EQ(got.env.try_get_str(0, "op"_hk), "kv_put");
}
