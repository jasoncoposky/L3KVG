#pragma once

#include "L3KVG/HLC.hpp"
#include "buffer.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace l3kvg {

enum class GraphCdcOp : uint8_t {
    NODE_PUT = 1,
    NODE_DEL = 2,
    EDGE_PUT = 3,
    EDGE_DEL = 4,
    KV_PUT   = 5,
    KV_DEL   = 6,
};

struct GraphCdcEvent {
    GraphCdcOp op{GraphCdcOp::NODE_PUT};
    uint64_t seq{0};
    HLCTimestamp hlc{};
    uint64_t node_id{0};   // for NODE_PUT / NODE_DEL
    uint64_t src_id{0};    // for EDGE_PUT / EDGE_DEL
    uint64_t dst_id{0};    // for EDGE_PUT / EDGE_DEL
    double weight{0.0};    // for EDGE_PUT / EDGE_DEL
    std::string label;     // for EDGE_PUT / EDGE_DEL
    std::string key;       // for KV_PUT / KV_DEL / NODE_*
    std::string payload;   // Morphe binary payload (zero base64/JSON transcoding on hot path)
};

/// Non-blocking, lock-free ZeroMQ PUB Change-Data-Capture (CDC) event bus for MorpheKVG.
///
/// Wire format: 2-frame ZeroMQ multipart message `[topic, morphe_envelope]`:
///   - Frame 0 (topic, UTF-8, ZMQ_SUBSCRIBE prefix-filterable):
///       `graph.node.put.<hex16>`
///       `graph.node.del.<hex16>`
///       `graph.edge.put.<label>.<src_hex16>`
///       `graph.edge.del.<label>.<src_hex16>`
///       `graph.kv.put.<key>`
///       `graph.kv.del.<key>`
///   - Frame 1 (morphe_envelope, binary Morphe Object):
///       `v` (i64=1), `seq` (i64), `op` (str), `topic` (str),
///       `hlc_wall` (i64), `hlc_logical` (i64), `hlc_node` (i64),
///       plus op-specific fields (`node_id`, `node_hex`, `key`, `payload` bytes,
///       or `src_id`, `src_hex`, `dst_id`, `dst_hex`, `label`, `weight`, `payload`).
class CdcBus {
public:
    using LocalListener = std::function<void(std::string_view topic, const GraphCdcEvent& ev)>;

    explicit CdcBus(size_t max_queue_size = 65536, int sndhwm = 10000);
    ~CdcBus();

    CdcBus(const CdcBus&) = delete;
    CdcBus& operator=(const CdcBus&) = delete;

    /// Starts the ZMQ_PUB publisher thread.
    /// - Bind mode (default, e.g. "tcp://127.0.0.1:5558" or "tcp://127.0.0.1:0"): binds ZMQ_PUB.
    /// - Connect mode (prefix "connect:" or ">", e.g. "connect:tcp://127.0.0.1:5559"): connects
    ///   ZMQ_PUB to a bound ZMQ_SUB collector (ideal for transient CLI tools and multi-agent workers).
    bool start(const std::string& endpoint);

    /// Gracefully drains pending events and stops the publisher thread.
    void stop();

    /// Enqueues a graph CDC event without blocking writers.
    void publish(GraphCdcEvent ev);

    /// Registers an optional in-process listener invoked on the publisher thread.
    void add_local_listener(LocalListener listener);

    static std::string format_hex_id(uint64_t id);
    static std::string format_topic(const GraphCdcEvent& ev);
    static void encode_envelope(const GraphCdcEvent& ev, std::string_view topic, lite3cpp::Buffer& out);

    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string bound_endpoint() const;
    [[nodiscard]] uint64_t published_count() const noexcept { return published_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t dropped_count() const noexcept { return dropped_.load(std::memory_order_relaxed); }
    [[nodiscard]] uint64_t last_seq() const noexcept { return seq_.load(std::memory_order_relaxed); }

private:
    void publisher_loop(const std::string& endpoint, std::function<void(bool, std::string)> on_bound);
    void emit_one(void* zmq_pub_socket, const GraphCdcEvent& ev, lite3cpp::Buffer& scratch);

    size_t max_queue_size_;
    int sndhwm_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<uint64_t> seq_{0};
    std::atomic<uint64_t> published_{0};
    std::atomic<uint64_t> dropped_{0};
    std::atomic<size_t> approx_queued_{0};

    mutable std::mutex endpoint_mu_;
    std::string bound_endpoint_;

    mutable std::mutex listeners_mu_;
    std::vector<LocalListener> listeners_;

    struct QueueImpl;
    std::unique_ptr<QueueImpl> queue_;
    std::thread pub_thread_;
};

} // namespace l3kvg
