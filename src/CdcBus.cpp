#include "L3KVG/CdcBus.hpp"
#include "blockingconcurrentqueue.h"

#include <zmq.hpp>

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <future>
#include <iostream>
#include <span>

namespace l3kvg {

namespace {

constexpr std::string_view op_name(GraphCdcOp op) noexcept {
    switch (op) {
        case GraphCdcOp::NODE_PUT: return "node_put";
        case GraphCdcOp::NODE_DEL: return "node_del";
        case GraphCdcOp::EDGE_PUT: return "edge_put";
        case GraphCdcOp::EDGE_DEL: return "edge_del";
        case GraphCdcOp::KV_PUT:   return "kv_put";
        case GraphCdcOp::KV_DEL:   return "kv_del";
    }
    return "node_put";
}

} // namespace

struct CdcBus::QueueImpl {
    moodycamel::BlockingConcurrentQueue<GraphCdcEvent> q;
    explicit QueueImpl(size_t cap) : q(cap) {}
};

CdcBus::CdcBus(size_t max_queue_size, int sndhwm)
    : max_queue_size_(max_queue_size),
      sndhwm_(sndhwm),
      queue_(std::make_unique<QueueImpl>(4096)) {}

CdcBus::~CdcBus() {
    stop();
}

std::string CdcBus::format_hex_id(uint64_t id) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(id));
    return std::string(buf, 16);
}

std::string CdcBus::format_topic(const GraphCdcEvent& ev) {
    switch (ev.op) {
        case GraphCdcOp::NODE_PUT:
            return "graph.node.put." + format_hex_id(ev.node_id);
        case GraphCdcOp::NODE_DEL:
            return "graph.node.del." + format_hex_id(ev.node_id);
        case GraphCdcOp::EDGE_PUT:
            return "graph.edge.put." + ev.label + "." + format_hex_id(ev.src_id);
        case GraphCdcOp::EDGE_DEL:
            return "graph.edge.del." + ev.label + "." + format_hex_id(ev.src_id);
        case GraphCdcOp::KV_PUT:
            return "graph.kv.put." + ev.key;
        case GraphCdcOp::KV_DEL:
            return "graph.kv.del." + ev.key;
    }
    return "graph.unknown";
}

void CdcBus::encode_envelope(const GraphCdcEvent& ev, std::string_view topic, lite3cpp::Buffer& out) {
    using namespace lite3cpp::literals;
    out.init_object();
    out.set_i64(0, "v"_hk, 1);
    out.set_i64(0, "seq"_hk, static_cast<int64_t>(ev.seq));
    out.set_str(0, "op"_hk, op_name(ev.op));
    out.set_str(0, "topic"_hk, topic);
    out.set_i64(0, "hlc_wall"_hk, static_cast<int64_t>(ev.hlc.wall_time));
    out.set_i64(0, "hlc_logical"_hk, static_cast<int64_t>(ev.hlc.logical));
    out.set_i64(0, "hlc_node"_hk, static_cast<int64_t>(ev.hlc.node_id));

    switch (ev.op) {
        case GraphCdcOp::NODE_PUT:
        case GraphCdcOp::NODE_DEL: {
            out.set_i64(0, "node_id"_hk, static_cast<int64_t>(ev.node_id));
            out.set_str(0, "node_hex"_hk, format_hex_id(ev.node_id));
            if (!ev.key.empty()) {
                out.set_str(0, "key"_hk, ev.key);
            }
            if (ev.op == GraphCdcOp::NODE_PUT && !ev.payload.empty()) {
                out.set_bytes(0, "payload"_hk,
                              std::span<const std::byte>(
                                  reinterpret_cast<const std::byte*>(ev.payload.data()),
                                  ev.payload.size()));
            }
            break;
        }
        case GraphCdcOp::EDGE_PUT:
        case GraphCdcOp::EDGE_DEL: {
            out.set_i64(0, "src_id"_hk, static_cast<int64_t>(ev.src_id));
            out.set_str(0, "src_hex"_hk, format_hex_id(ev.src_id));
            out.set_i64(0, "dst_id"_hk, static_cast<int64_t>(ev.dst_id));
            out.set_str(0, "dst_hex"_hk, format_hex_id(ev.dst_id));
            out.set_str(0, "label"_hk, ev.label);
            out.set_f64(0, "weight"_hk, ev.weight);
            if (ev.op == GraphCdcOp::EDGE_PUT && !ev.payload.empty()) {
                out.set_bytes(0, "payload"_hk,
                              std::span<const std::byte>(
                                  reinterpret_cast<const std::byte*>(ev.payload.data()),
                                  ev.payload.size()));
            }
            break;
        }
        case GraphCdcOp::KV_PUT:
        case GraphCdcOp::KV_DEL: {
            out.set_str(0, "key"_hk, ev.key);
            if (ev.op == GraphCdcOp::KV_PUT && !ev.payload.empty()) {
                out.set_bytes(0, "payload"_hk,
                              std::span<const std::byte>(
                                  reinterpret_cast<const std::byte*>(ev.payload.data()),
                                  ev.payload.size()));
            }
            break;
        }
    }
}

bool CdcBus::start(const std::string& endpoint) {
    if (running_.load(std::memory_order_acquire)) {
        return true;
    }
    stop_requested_.store(false, std::memory_order_release);

    std::promise<std::pair<bool, std::string>> bound_promise;
    auto bound_future = bound_promise.get_future();

    pub_thread_ = std::thread([this, endpoint, p = std::move(bound_promise)]() mutable {
        publisher_loop(endpoint, [&p](bool ok, std::string resolved) {
            p.set_value({ok, std::move(resolved)});
        });
    });

    auto [ok, resolved] = bound_future.get();
    if (!ok) {
        if (pub_thread_.joinable()) {
            pub_thread_.join();
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(endpoint_mu_);
        bound_endpoint_ = std::move(resolved);
    }
    return true;
}

void CdcBus::stop() {
    if (!pub_thread_.joinable()) {
        running_.store(false, std::memory_order_release);
        return;
    }
    stop_requested_.store(true, std::memory_order_release);
    queue_->q.enqueue(GraphCdcEvent{});
    pub_thread_.join();
    running_.store(false, std::memory_order_release);
}

void CdcBus::publish(GraphCdcEvent ev) {
    if (!running_.load(std::memory_order_relaxed)) {
        return;
    }
    const size_t cur = approx_queued_.load(std::memory_order_relaxed);
    if (cur >= max_queue_size_) [[unlikely]] {
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ev.seq = seq_.fetch_add(1, std::memory_order_relaxed) + 1;
    approx_queued_.fetch_add(1, std::memory_order_relaxed);
    queue_->q.enqueue(std::move(ev));
}

void CdcBus::add_local_listener(LocalListener listener) {
    std::lock_guard<std::mutex> lk(listeners_mu_);
    listeners_.push_back(std::move(listener));
}

std::string CdcBus::bound_endpoint() const {
    std::lock_guard<std::mutex> lk(endpoint_mu_);
    return bound_endpoint_;
}

void CdcBus::emit_one(void* zmq_pub_socket, const GraphCdcEvent& ev, lite3cpp::Buffer& scratch) {
    if (ev.seq == 0) {
        return; // wake sentinel
    }
    const std::string topic = format_topic(ev);
    {
        std::lock_guard<std::mutex> lk(listeners_mu_);
        for (const auto& fn : listeners_) {
            if (fn) fn(topic, ev);
        }
    }

    encode_envelope(ev, topic, scratch);

    auto* sock = static_cast<zmq::socket_t*>(zmq_pub_socket);
    try {
        zmq::message_t topic_msg(topic.data(), topic.size());
        zmq::message_t body_msg(scratch.data(), scratch.size());
        auto r1 = sock->send(topic_msg, zmq::send_flags::sndmore | zmq::send_flags::dontwait);
        if (r1.has_value()) {
            auto r2 = sock->send(body_msg, zmq::send_flags::dontwait);
            if (r2.has_value()) {
                published_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        dropped_.fetch_add(1, std::memory_order_relaxed);
    } catch (const std::exception&) {
        dropped_.fetch_add(1, std::memory_order_relaxed);
    }
}

void CdcBus::publisher_loop(const std::string& endpoint,
                            std::function<void(bool, std::string)> on_bound) {
    zmq::context_t ctx(1);
    bool connect_mode = false;
    std::string target_ep = endpoint;
    if (target_ep.starts_with("connect:")) {
        connect_mode = true;
        target_ep.erase(0, 8);
    } else if (target_ep.starts_with(">")) {
        connect_mode = true;
        target_ep.erase(0, 1);
    }
    // Use XPUB in connect_mode (wire-identical to PUB for all SUB peers) so we can
    // deterministically wait for the collector's subscription frame (~1ms) instead of
    // blind sleeping against ZMQ slow-joiner.
    zmq::socket_t pub(ctx, connect_mode ? zmq::socket_type::xpub : zmq::socket_type::pub);
    try {
        pub.set(zmq::sockopt::sndhwm, sndhwm_);
        pub.set(zmq::sockopt::linger, connect_mode ? 250 : 0);
        if (connect_mode) {
            pub.connect(target_ep);
            zmq::pollitem_t item{pub.handle(), 0, ZMQ_POLLIN, 0};
            if (zmq::poll(&item, 1, std::chrono::milliseconds(200)) > 0 && (item.revents & ZMQ_POLLIN)) {
                zmq::message_t sub_frame;
                (void)pub.recv(sub_frame, zmq::recv_flags::dontwait);
            }
            running_.store(true, std::memory_order_release);
            on_bound(true, target_ep);
        } else {
            pub.bind(target_ep);
            std::string resolved = pub.get(zmq::sockopt::last_endpoint);
            running_.store(true, std::memory_order_release);
            on_bound(true, std::move(resolved));
        }
    } catch (const std::exception& e) {
        std::cerr << "[MorpheKVG CdcBus] Failed to " << (connect_mode ? "connect" : "bind")
                  << " '" << endpoint << "': " << e.what() << "\n";
        on_bound(false, {});
        return;
    }

    lite3cpp::Buffer scratch(4096);
    std::vector<GraphCdcEvent> batch(128);

    while (!stop_requested_.load(std::memory_order_acquire)) {
        size_t n = queue_->q.wait_dequeue_bulk_timed(
            batch.data(), batch.size(), std::chrono::milliseconds(20));
        if (n == 0) continue;
        for (size_t i = 0; i < n; ++i) {
            if (batch[i].seq != 0) {
                approx_queued_.fetch_sub(1, std::memory_order_relaxed);
                emit_one(&pub, batch[i], scratch);
            }
            batch[i] = GraphCdcEvent{};
        }
    }

    // Final drain on shutdown
    for (;;) {
        size_t n = queue_->q.try_dequeue_bulk(batch.data(), batch.size());
        if (n == 0) break;
        for (size_t i = 0; i < n; ++i) {
            if (batch[i].seq != 0) {
                approx_queued_.fetch_sub(1, std::memory_order_relaxed);
                emit_one(&pub, batch[i], scratch);
            }
            batch[i] = GraphCdcEvent{};
        }
    }
}

} // namespace l3kvg
