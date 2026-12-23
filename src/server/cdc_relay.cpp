// Standalone zero-dependency ZMQ_SUB -> HTTP SSE live CDC relay for MorpheKV / MorpheKVG / Telos.
// Subscribes to one or more ZMQ_PUB CDC endpoints publishing 2-frame [topic, morphe_envelope]
// deltas, decodes Morphe binary envelopes natively using lite3-cpp (Telos-verified), and fans
// out HLC-ordered JSON events over Server-Sent Events (/api/cdc/stream) with Last-Event-ID replay.

#include "buffer.hpp"
#include "json.hpp"
#include "httplib.h"

#include <zmq.hpp>
#include <zmq_addon.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> s_running{true};
std::atomic<httplib::Server*> s_svr{nullptr};

void on_signal(int) {
    s_running.store(false, std::memory_order_relaxed);
    if (auto* svr = s_svr.load(std::memory_order_relaxed)) {
        svr->stop();
    }
}

struct RelayEvent {
    uint64_t id{0};
    std::string topic;
    std::string op;
    std::string json_line; // pre-serialized JSON object for zero-overhead fan-out
};

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

/// Decodes a Morphe binary CDC envelope into a compact JSON string for browser SSE clients.
/// If the nested `payload` bytes are themselves a Morphe Object/Array, decodes them natively to
/// embedded JSON; if plain JSON text, embeds directly; otherwise emits as escaped string.
std::string decode_morphe_envelope_to_json(uint64_t relay_id,
                                           std::string_view topic,
                                           const uint8_t* data,
                                           size_t len,
                                           std::string& op_out) {
    using namespace lite3cpp::literals;
    if (len < sizeof(lite3cpp::PackedNodeLayout)) {
        op_out = "raw";
        return "{\"relay_id\":" + std::to_string(relay_id) +
               ",\"topic\":\"" + json_escape(topic) + "\",\"op\":\"raw\"}";
    }
    lite3cpp::BufferView env(data, len);
    const int64_t seq = env.try_get_i64(0, "seq"_hk).value_or(0);
    const std::string_view op = env.try_get_str(0, "op"_hk).value_or("event");
    op_out.assign(op.data(), op.size());
    const int64_t hlc_wall = env.try_get_i64(0, "hlc_wall"_hk).value_or(0);
    const int64_t hlc_logical = env.try_get_i64(0, "hlc_logical"_hk).value_or(0);
    const int64_t hlc_node = env.try_get_i64(0, "hlc_node"_hk).value_or(0);

    std::string j;
    j.reserve(256);
    j += "{\"relay_id\":";
    j += std::to_string(relay_id);
    j += ",\"seq\":";
    j += std::to_string(seq);
    j += ",\"op\":\"";
    j += json_escape(op);
    j += "\",\"topic\":\"";
    j += json_escape(topic);
    j += "\",\"hlc\":{\"wall\":";
    j += std::to_string(hlc_wall);
    j += ",\"logical\":";
    j += std::to_string(hlc_logical);
    j += ",\"node\":";
    j += std::to_string(hlc_node);
    j += "}";

    if (auto key = env.try_get_str(0, "key"_hk)) {
        j += ",\"key\":\"";
        j += json_escape(*key);
        j += "\"";
    }
    if (auto nid = env.try_get_i64(0, "node_id"_hk)) {
        j += ",\"node_id\":";
        j += std::to_string(*nid);
    }
    if (auto nhex = env.try_get_str(0, "node_hex"_hk)) {
        j += ",\"node_hex\":\"";
        j += json_escape(*nhex);
        j += "\"";
    }
    if (auto sid = env.try_get_i64(0, "src_id"_hk)) {
        j += ",\"src_id\":";
        j += std::to_string(*sid);
    }
    if (auto shex = env.try_get_str(0, "src_hex"_hk)) {
        j += ",\"src_hex\":\"";
        j += json_escape(*shex);
        j += "\"";
    }
    if (auto did = env.try_get_i64(0, "dst_id"_hk)) {
        j += ",\"dst_id\":";
        j += std::to_string(*did);
    }
    if (auto dhex = env.try_get_str(0, "dst_hex"_hk)) {
        j += ",\"dst_hex\":\"";
        j += json_escape(*dhex);
        j += "\"";
    }
    if (auto lbl = env.try_get_str(0, "label"_hk)) {
        j += ",\"label\":\"";
        j += json_escape(*lbl);
        j += "\"";
    }
    if (auto w = env.try_get_f64(0, "weight"_hk)) {
        j += ",\"weight\":";
        j += std::to_string(*w);
    }
    if (auto fld = env.try_get_str(0, "field"_hk)) {
        j += ",\"field\":\"";
        j += json_escape(*fld);
        j += "\"";
    }
    if (auto vi = env.try_get_i64(0, "val_i64"_hk)) {
        j += ",\"val_i64\":";
        j += std::to_string(*vi);
    }
    if (auto vs = env.try_get_str(0, "val_str"_hk)) {
        j += ",\"val_str\":\"";
        j += json_escape(*vs);
        j += "\"";
    }
    if (auto payload = env.try_get_bytes(0, "payload"_hk); payload && !payload->empty()) {
        const auto* p = reinterpret_cast<const uint8_t*>(payload->data());
        const size_t sz = payload->size();
        bool decoded_json = false;
        if (sz >= sizeof(lite3cpp::PackedNodeLayout) && (p[0] == 0x06 || p[0] == 0x07)) {
            try {
                lite3cpp::Buffer view_buf = lite3cpp::Buffer::from_view(p, sz);
                std::string nested = lite3cpp::lite3_json::to_json_string(view_buf, 0);
                if (!nested.empty()) {
                    j += ",\"payload\":";
                    j += nested;
                    decoded_json = true;
                }
            } catch (...) {}
        }
        if (!decoded_json) {
            std::string_view sv(reinterpret_cast<const char*>(p), sz);
            size_t non_ws = sv.find_first_not_of(" \t\r\n");
            if (non_ws != std::string_view::npos &&
                (sv[non_ws] == '{' || sv[non_ws] == '[')) {
                j += ",\"payload\":";
                j.append(sv.data(), sv.size());
            } else {
                j += ",\"payload\":\"";
                j += json_escape(sv);
                j += "\"";
            }
        }
    }

    j += "}";
    return j;
}

class EventHub {
public:
    explicit EventHub(size_t history_cap = 2048) : history_cap_(history_cap) {}

    void push(std::string topic, const uint8_t* data, size_t len) {
        RelayEvent ev;
        ev.id = next_id_.fetch_add(1, std::memory_order_relaxed) + 1;
        ev.topic = std::move(topic);
        ev.json_line = decode_morphe_envelope_to_json(ev.id, ev.topic, data, len, ev.op);
        {
            std::lock_guard<std::mutex> lk(mu_);
            history_.push_back(std::move(ev));
            if (history_.size() > history_cap_) {
                history_.pop_front();
            }
        }
        cv_.notify_all();
    }

    std::vector<RelayEvent> snapshot_since(uint64_t after_id, std::string_view prefix) const {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<RelayEvent> out;
        for (const auto& ev : history_) {
            if (ev.id > after_id && (prefix.empty() || ev.topic.starts_with(prefix))) {
                out.push_back(ev);
            }
        }
        return out;
    }

    std::vector<RelayEvent> wait_since(uint64_t after_id,
                                       std::string_view prefix,
                                       std::chrono::milliseconds timeout) const {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait_for(lk, timeout, [&]() {
            if (!s_running.load(std::memory_order_relaxed)) return true;
            return !history_.empty() && history_.back().id > after_id;
        });
        std::vector<RelayEvent> out;
        for (const auto& ev : history_) {
            if (ev.id > after_id && (prefix.empty() || ev.topic.starts_with(prefix))) {
                out.push_back(ev);
            }
        }
        return out;
    }

    void wake_all() { cv_.notify_all(); }

    uint64_t total_events() const noexcept { return next_id_.load(std::memory_order_relaxed); }

private:
    size_t history_cap_;
    std::atomic<uint64_t> next_id_{0};
    mutable std::mutex mu_;
    mutable std::condition_variable cv_;
    std::deque<RelayEvent> history_;
};

} // namespace

int main(int argc, char* argv[]) {
    std::vector<std::string> sub_endpoints;
    std::vector<std::string> sub_bind_endpoints;
    std::vector<std::string> topic_filters;
    std::string http_host = "127.0.0.1";
    int http_port = 8090;
    std::string static_dir;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--sub" && i + 1 < argc) {
            sub_endpoints.emplace_back(argv[++i]);
        } else if (arg == "--sub-bind" && i + 1 < argc) {
            sub_bind_endpoints.emplace_back(argv[++i]);
        } else if (arg == "--topic" && i + 1 < argc) {
            topic_filters.emplace_back(argv[++i]);
        } else if (arg == "--host" && i + 1 < argc) {
            http_host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            http_port = std::stoi(argv[++i]);
        } else if (arg == "--static" && i + 1 < argc) {
            static_dir = argv[++i];
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: morphe_cdc_relay [--sub <zmq_pub_ep>] [--sub-bind <zmq_bind_ep>] "
                         "[--topic <prefix>] [--host 127.0.0.1] [--port 8090] [--static <dir>]\n";
            return 0;
        }
    }

    if (sub_endpoints.empty() && sub_bind_endpoints.empty()) {
        sub_endpoints.push_back("tcp://127.0.0.1:5558");
    }
    if (topic_filters.empty()) {
        topic_filters.push_back(""); // subscribe to all topics
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif

    EventHub hub(2048);
    std::atomic<int> active_clients{0};

    std::thread sub_thread([&]() {
        zmq::context_t ctx(1);
        zmq::socket_t sub(ctx, zmq::socket_type::sub);
        sub.set(zmq::sockopt::rcvhwm, 20000);
        sub.set(zmq::sockopt::rcvtimeo, 50);
        sub.set(zmq::sockopt::linger, 0);

        for (const auto& f : topic_filters) {
            sub.set(zmq::sockopt::subscribe, f);
        }
        for (const auto& ep : sub_bind_endpoints) {
            try {
                sub.bind(ep);
                std::cout << "[morphe_cdc_relay] ZMQ_SUB bound on "
                          << sub.get(zmq::sockopt::last_endpoint) << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "[morphe_cdc_relay] Failed to bind " << ep << ": " << e.what() << std::endl;
            }
        }
        for (const auto& ep : sub_endpoints) {
            try {
                sub.connect(ep);
                std::cout << "[morphe_cdc_relay] ZMQ_SUB connected to " << ep << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "[morphe_cdc_relay] Failed to connect " << ep << ": " << e.what() << std::endl;
            }
        }

        std::vector<zmq::message_t> frames;
        frames.reserve(4);
        while (s_running.load(std::memory_order_relaxed)) {
            frames.clear();
            try {
                auto res = zmq::recv_multipart(sub, std::back_inserter(frames));
                if (!res || frames.size() < 2) continue;
                std::string topic(static_cast<const char*>(frames[0].data()), frames[0].size());
                hub.push(std::move(topic),
                         static_cast<const uint8_t*>(frames[1].data()),
                         frames[1].size());
            } catch (const zmq::error_t& e) {
                if (e.num() == ETERM || e.num() == EINTR) break;
            } catch (...) {}
        }
    });

    httplib::Server svr;
    s_svr.store(&svr, std::memory_order_relaxed);

    svr.set_default_headers({
        {"Access-Control-Allow-Origin", "*"},
        {"Access-Control-Allow-Methods", "GET, OPTIONS"},
        {"Access-Control-Allow-Headers", "Content-Type, Last-Event-ID"},
    });

    if (!static_dir.empty()) {
        svr.set_mount_point("/", static_dir);
    }

    svr.Get("/api/health", [&](const httplib::Request&, httplib::Response& res) {
        std::string body = "{\"ok\":true,\"events\":" + std::to_string(hub.total_events()) +
                           ",\"clients\":" + std::to_string(active_clients.load()) + "}";
        res.set_content(body, "application/json");
    });

    svr.Get("/api/cdc/recent", [&](const httplib::Request& req, httplib::Response& res) {
        uint64_t after_id = 0;
        if (req.has_param("after")) {
            try { after_id = std::stoull(req.get_param_value("after")); } catch (...) {}
        }
        std::string prefix = req.has_param("prefix") ? req.get_param_value("prefix") : "";
        auto items = hub.snapshot_since(after_id, prefix);
        std::string body = "[";
        for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) body.push_back(',');
            body += items[i].json_line;
        }
        body.push_back(']');
        res.set_content(body, "application/json");
    });

    svr.Get("/api/cdc/stream", [&](const httplib::Request& req, httplib::Response& res) {
        uint64_t last_id = 0;
        if (req.has_header("Last-Event-ID")) {
            try { last_id = std::stoull(req.get_header_value("Last-Event-ID")); } catch (...) {}
        } else if (req.has_param("after")) {
            try { last_id = std::stoull(req.get_param_value("after")); } catch (...) {}
        }
        std::string prefix = req.has_param("prefix") ? req.get_param_value("prefix") : "";

        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");

        auto cursor = std::make_shared<uint64_t>(last_id);
        active_clients.fetch_add(1, std::memory_order_relaxed);

        res.set_chunked_content_provider(
            "text/event-stream",
            [&hub, cursor, prefix](size_t, httplib::DataSink& sink) {
                if (!s_running.load(std::memory_order_relaxed)) {
                    sink.done();
                    return false;
                }
                auto batch = hub.wait_since(*cursor, prefix, std::chrono::milliseconds(1000));
                if (batch.empty()) {
                    static constexpr char kPing[] = ": keepalive\n\n";
                    return sink.write(kPing, sizeof(kPing) - 1);
                }
                std::string chunk;
                chunk.reserve(batch.size() * 192);
                for (const auto& ev : batch) {
                    chunk += "id: ";
                    chunk += std::to_string(ev.id);
                    chunk += "\nevent: ";
                    chunk += ev.op;
                    chunk += "\ndata: ";
                    chunk += ev.json_line;
                    chunk += "\n\n";
                    if (ev.id > *cursor) {
                        *cursor = ev.id;
                    }
                }
                return sink.write(chunk.data(), chunk.size());
            },
            [&active_clients](bool) {
                active_clients.fetch_sub(1, std::memory_order_relaxed);
            });
    });

    std::cout << "[morphe_cdc_relay] HTTP/SSE relay listening on http://" << http_host
              << ":" << http_port << " (stream: /api/cdc/stream)" << std::endl;
    const bool ok = svr.listen(http_host, http_port);

    s_running.store(false, std::memory_order_relaxed);
    hub.wake_all();
    s_svr.store(nullptr, std::memory_order_relaxed);
    if (sub_thread.joinable()) sub_thread.join();

    return ok ? 0 : 1;
}
