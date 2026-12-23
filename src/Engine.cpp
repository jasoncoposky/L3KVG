#include "L3KVG/Engine.hpp"
#include "L3KVG/Node.hpp"
#include "L3KVG/Query.hpp"
#include "L3KVG/KeyBuilder.hpp"
#include "L3KVG/MutationBatch.hpp"
#include "L3KVG/SynthBridge.hpp"
#include "engine/store.hpp"
#include <algorithm>
#include <bit>
#include <charconv>
#include <iomanip>
#include <optional>
#include <sstream>
#include <iostream>
#include <filesystem>
#include <fstream>


namespace l3kvg {

namespace {

void copy_batch_edge_array(lite3cpp::BufferView src, size_t src_arr_ofs, lite3cpp::Buffer& dst, size_t dst_arr_ofs);

void copy_batch_edge_props(lite3cpp::BufferView src, size_t src_obj_ofs, lite3cpp::Buffer& dst, size_t dst_obj_ofs) {
    const uint8_t* base = src.data();
    const size_t bound = src.size();
    for (auto it = src.begin(src_obj_ofs), end = src.end(src_obj_ofs); it != end; ++it) {
        lite3cpp::HashedKey hk(it->key);
        const size_t pofs = it->value_offset + 1;
        if (pofs > bound) continue;
        const size_t rem = bound - pofs;
        switch (it->value_type) {
            case lite3cpp::Type::Int64: {
                if (rem < sizeof(int64_t)) break;
                int64_t v = 0;
                std::memcpy(&v, base + pofs, sizeof(v));
                dst.set_i64(dst_obj_ofs, hk, v);
                break;
            }
            case lite3cpp::Type::Float64: {
                if (rem < sizeof(double)) break;
                double v = 0.0;
                std::memcpy(&v, base + pofs, sizeof(v));
                dst.set_f64(dst_obj_ofs, hk, v);
                break;
            }
            case lite3cpp::Type::String: {
                if (rem < sizeof(uint32_t)) break;
                uint32_t sz = 0;
                std::memcpy(&sz, base + pofs, sizeof(sz));
                if (sz > rem - sizeof(uint32_t)) break;
                dst.set_str(dst_obj_ofs, hk, std::string_view(reinterpret_cast<const char*>(base + pofs + 4), sz));
                break;
            }
            case lite3cpp::Type::Bool:
                if (rem >= 1) dst.set_bool(dst_obj_ofs, hk, base[pofs] != 0);
                break;
            case lite3cpp::Type::Null:
                dst.set_null(dst_obj_ofs, hk);
                break;
            case lite3cpp::Type::Bytes: {
                if (rem < sizeof(uint32_t)) break;
                uint32_t sz = 0;
                std::memcpy(&sz, base + pofs, sizeof(sz));
                if (sz > rem - sizeof(uint32_t)) break;
                dst.set_bytes(dst_obj_ofs, hk, std::span<const std::byte>(reinterpret_cast<const std::byte*>(base + pofs + 4), sz));
                break;
            }
            case lite3cpp::Type::Object: {
                if (rem < lite3cpp::config::node_size) break;
                size_t child_dst = dst.set_obj(dst_obj_ofs, hk);
                copy_batch_edge_props(src, pofs, dst, child_dst);
                break;
            }
            case lite3cpp::Type::Array: {
                if (rem < lite3cpp::config::node_size) break;
                size_t child_dst = dst.set_arr(dst_obj_ofs, hk);
                copy_batch_edge_array(src, pofs, dst, child_dst);
                break;
            }
            default:
                break;
        }
    }
}

void copy_batch_edge_array(lite3cpp::BufferView src, size_t src_arr_ofs, lite3cpp::Buffer& dst, size_t dst_arr_ofs) {
    const uint8_t* base = src.data();
    const size_t bound = src.size();
    for (auto it = src.begin(src_arr_ofs), end = src.end(src_arr_ofs); it != end; ++it) {
        const size_t pofs = it->value_offset + 1;
        if (pofs > bound) continue;
        const size_t rem = bound - pofs;
        switch (it->value_type) {
            case lite3cpp::Type::Int64: {
                if (rem < sizeof(int64_t)) break;
                int64_t v = 0;
                std::memcpy(&v, base + pofs, sizeof(v));
                dst.arr_append_i64(dst_arr_ofs, v);
                break;
            }
            case lite3cpp::Type::Float64: {
                if (rem < sizeof(double)) break;
                double v = 0.0;
                std::memcpy(&v, base + pofs, sizeof(v));
                dst.arr_append_f64(dst_arr_ofs, v);
                break;
            }
            case lite3cpp::Type::String: {
                if (rem < sizeof(uint32_t)) break;
                uint32_t sz = 0;
                std::memcpy(&sz, base + pofs, sizeof(sz));
                if (sz > rem - sizeof(uint32_t)) break;
                dst.arr_append_str(dst_arr_ofs, std::string_view(reinterpret_cast<const char*>(base + pofs + 4), sz));
                break;
            }
            case lite3cpp::Type::Bool:
                if (rem >= 1) dst.arr_append_bool(dst_arr_ofs, base[pofs] != 0);
                break;
            case lite3cpp::Type::Null:
                dst.arr_append_null(dst_arr_ofs);
                break;
            case lite3cpp::Type::Bytes: {
                if (rem < sizeof(uint32_t)) break;
                uint32_t sz = 0;
                std::memcpy(&sz, base + pofs, sizeof(sz));
                if (sz > rem - sizeof(uint32_t)) break;
                dst.arr_append_bytes(dst_arr_ofs, std::span<const std::byte>(reinterpret_cast<const std::byte*>(base + pofs + 4), sz));
                break;
            }
            case lite3cpp::Type::Object: {
                if (rem < lite3cpp::config::node_size) break;
                size_t child_dst = dst.arr_append_obj(dst_arr_ofs);
                copy_batch_edge_props(src, pofs, dst, child_dst);
                break;
            }
            case lite3cpp::Type::Array: {
                if (rem < lite3cpp::config::node_size) break;
                size_t child_dst = dst.arr_append_arr(dst_arr_ofs);
                copy_batch_edge_array(src, pofs, dst, child_dst);
                break;
            }
            default:
                break;
        }
    }
}

void apply_inc_node_int_to_buffer(lite3cpp::Buffer& nbuf, std::string_view key, int64_t delta) {
    using namespace lite3cpp::literals;
    if (nbuf.size() < sizeof(lite3cpp::PackedNodeLayout)) {
        nbuf.init_object();
    }
    lite3cpp::HashedKey hk(key);

    auto try_inc_at = [&](lite3cpp::Buffer& b, size_t obj_ofs) -> bool {
        auto t = b.get_type_noexcept(obj_ofs, hk);
        if (t == lite3cpp::Type::Int64) {
            int64_t cur = b.get_i64(obj_ofs, hk);
            b.set_i64(obj_ofs, hk, cur + delta);
            return true;
        }
        if (t == lite3cpp::Type::String) {
            std::string_view sv = b.get_str(obj_ofs, hk);
            int64_t cur = 0;
            if (!sv.empty()) {
                auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), cur);
                if (ec != std::errc{}) {
                    try { cur = std::stoll(std::string(sv)); } catch (...) { cur = 0; }
                }
            }
            std::string updated = std::to_string(cur + delta);
            b.set_str(obj_ofs, hk, updated);
            return true;
        }
        if (t == lite3cpp::Type::Float64) {
            int64_t cur = static_cast<int64_t>(b.get_f64(obj_ofs, hk));
            b.set_i64(obj_ofs, hk, cur + delta);
            return true;
        }
        return false;
    };

    if (try_inc_at(nbuf, 0)) {
        return;
    }
    if (nbuf.get_type_noexcept(0, "properties"_hk) == lite3cpp::Type::Object) {
        size_t p_ofs = nbuf.get_obj(0, "properties"_hk);
        if (try_inc_at(nbuf, p_ofs)) {
            return;
        }
    }
    if (nbuf.get_type_noexcept(0, "_binary"_hk) == lite3cpp::Type::Bytes) {
        auto bin = nbuf.get_bytes(0, "_binary"_hk);
        if (bin.size() >= sizeof(lite3cpp::PackedNodeLayout)) {
            lite3cpp::Buffer nested(reinterpret_cast<const uint8_t*>(bin.data()), bin.size());
            if (try_inc_at(nested, 0)) {
                nbuf.set_bytes(0, "_binary"_hk,
                               std::span<const std::byte>(reinterpret_cast<const std::byte*>(nested.data()), nested.size()));
                return;
            }
        }
    }
    nbuf.set_i64(0, hk, delta);
}

std::optional<uint64_t> parse_node_key_id(std::string_view key) noexcept {
    if (key.size() > 4 && key.starts_with("n:{") && key.back() == '}') {
        uint64_t nid = 0;
        const std::string_view hex = key.substr(3, key.size() - 4);
        auto [ptr, ec] = std::from_chars(hex.data(), hex.data() + hex.size(), nid, 16);
        if (ec == std::errc{} && ptr == hex.data() + hex.size()) {
            return nid;
        }
    }
    return std::nullopt;
}

size_t key_rmw_stripe(std::string_view key, std::optional<uint64_t> node_id, size_t num_stripes) noexcept {
    if (node_id.has_value()) {
        return static_cast<size_t>(*node_id & (num_stripes - 1));
    }
    return std::hash<std::string_view>{}(key) & (num_stripes - 1);
}

dendron::ActiveValidationResult maybe_migrate_old_view(
    const dendron::ActiveType& target_type,
    const dendron::ActiveTypeRegistry& registry,
    lite3cpp::BufferView old_view,
    lite3cpp::Buffer& migrated_buf,
    dendron::EvalFrame& frame,
    lite3cpp::BufferView ctx,
    lite3cpp::BufferView& out_view) {
    out_view = old_view;
    static constexpr lite3cpp::HashedKey kHkType("__type");
    static constexpr lite3cpp::HashedKey kHkFp("__fp");

    std::string old_ver;
    try {
        if (auto fp_opt = old_view.try_get_i64(0, kHkFp); fp_opt.has_value()) {
            const uint64_t fp = static_cast<uint64_t>(*fp_opt);
            if (fp == target_type.type_fingerprint()) {
                return dendron::ActiveValidationResult{true, dendron::ErrorCode::Ok, {}, {}};
            }
            if (auto fp_type = registry.find_by_fingerprint(fp)) {
                if (fp_type->name() == target_type.name() && fp_type->version() != target_type.version()) {
                    old_ver = fp_type->version();
                }
            }
        }
        if (old_ver.empty()) {
            if (auto type_tag = old_view.try_get_str(0, kHkType); type_tag.has_value()) {
                const size_t at = type_tag->find('@');
                if (at != std::string_view::npos && at > 0 && at + 1 < type_tag->size()) {
                    const std::string_view tag_name = type_tag->substr(0, at);
                    const std::string_view tag_ver = type_tag->substr(at + 1);
                    if (tag_name == target_type.name() && tag_ver != target_type.version()) {
                        old_ver.assign(tag_ver.data(), tag_ver.size());
                    }
                }
            }
        }
    } catch (...) {
        return dendron::ActiveValidationResult{
            false,
            dendron::ErrorCode::WireDecodeError,
            {},
            "Failed to inspect stored object type tags",
        };
    }

    if (old_ver.empty()) {
        return dendron::ActiveValidationResult{true, dendron::ErrorCode::Ok, {}, {}};
    }

    auto mig_res = target_type.migrate(old_view, old_ver, migrated_buf, frame, ctx);
    if (!mig_res.ok) {
        return mig_res;
    }
    out_view = migrated_buf.view();
    return dendron::ActiveValidationResult{true, dendron::ErrorCode::Ok, {}, {}};
}

} // namespace

static std::atomic<uint64_t> s_next_engine_instance_id{1};

Engine::Engine(const std::string &db_path, uint32_t node_id, std::shared_ptr<lite3::ConsistentHash> ring, size_t thread_pool_size, Settings settings)
    : db_path_(db_path), resolver_(std::move(ring), node_id), settings_(std::move(settings)), engine_instance_id_(s_next_engine_instance_id.fetch_add(1, std::memory_order_relaxed)), hlc_(node_id) {
  settings_.node_id = node_id;
  std::string store_wal_path = db_path;
  std::string wal_path;
  if (!db_path.empty() && db_path != ":memory:") {
      std::error_code ec;
      if (std::filesystem::is_regular_file(db_path, ec)) {
          store_wal_path = db_path;
          wal_path = db_path + ".edges.wal";
          dict_path_ = db_path + ".labels.dict";
      } else if (std::filesystem::is_directory(db_path, ec)) {
          store_wal_path = db_path + "/kv.wal";
          wal_path = db_path + "/edges.wal";
          dict_path_ = db_path + "/labels.dict";
      } else {
          std::error_code dir_ec;
          if (std::filesystem::create_directories(db_path, dir_ec) || std::filesystem::is_directory(db_path, dir_ec)) {
              store_wal_path = db_path + "/kv.wal";
              wal_path = db_path + "/edges.wal";
              dict_path_ = db_path + "/labels.dict";
          } else {
              store_wal_path = db_path;
              wal_path = db_path + ".edges.wal";
              dict_path_ = db_path + ".labels.dict";
          }
      }
  }
  store_ = std::make_unique<l3kv::Engine>(store_wal_path, node_id);
  pool_ = std::make_shared<ThreadPool>(thread_pool_size);
  remote_client_ = std::make_unique<RemoteL3KVClient>(settings_);
  remote_client_->set_thread_pool(pool_);
  
  auto replication_cb = [this](const std::string& key, const std::string& payload) {
      this->broadcast_replication(key, payload, this->resolver_.get_local_cluster_id());
  };

  edge_coordinator_ = std::make_unique<EdgeCoordinator>(store_.get(), resolver_, *remote_client_, node_id, pool_, settings_, replication_cb);
  
  for (size_t i = 0; i < settings_.node_cache_shards; ++i) {
    cache_shards_.push_back(std::make_unique<CacheShard>());
  }

  if (!dict_path_.empty()) {
      if (std::filesystem::exists(dict_path_)) {
          try {
              std::ifstream ifs(dict_path_);
              std::string line;
              while (std::getline(ifs, line)) {
                  if (!line.empty() && line.back() == '\r') {
                      line.pop_back();
                  }
                  if (!line.empty()) {
                      label_registry_.get_or_register(line);
                  }
              }
          } catch (...) {
          }
      }
      label_registry_.set_dict_path(dict_path_);
  }

  if (!wal_path.empty()) {
      try {
          std::error_code ec;
          std::filesystem::create_directories(std::filesystem::path(wal_path).parent_path(), ec);
          edge_wal_ = std::make_unique<BinaryEdgeWAL>(wal_path);
          size_t recovered_edges = edge_wal_->recover(adjacency_store_);
          size_t active_edges = adjacency_store_.total_active_edges();
          uint64_t edge_wal_bytes = edge_wal_->file_size();
          if ((edge_wal_bytes > 16ULL * 1024 * 1024 && recovered_edges > active_edges * 2) ||
              (edge_wal_bytes > 128ULL * 1024 * 1024 && recovered_edges > active_edges + 50000)) {
              edge_wal_->compact(adjacency_store_);
          }
      } catch (...) {
          edge_wal_.reset();
      }
  }

  if (adjacency_store_.total_active_edges() == 0 &&
      !store_->get_prefix_keys_all_shards("e:", "", 1).empty()) {
      has_legacy_kv_edges_.store(true, std::memory_order_relaxed);
  }

  if (!settings_.cdc_pub_endpoint.empty()) {
      enable_cdc(settings_.cdc_pub_endpoint, settings_.cdc_max_queue_size, settings_.cdc_sndhwm);
  }
}

Engine::~Engine() {
  disable_cdc();

  if (edge_wal_) {
      edge_wal_->flush();
      edge_wal_->close();
  }
  if (!dict_path_.empty()) {
      label_registry_.persist();
  }

  // 1. Stop the EdgeCoordinator (which may use the pool)
  edge_coordinator_.reset();
  
  // 2. Stop the ThreadPool and wait for all background tasks to finish.
  // This must happen while the RemoteL3KVClient (and its ZMQ context) is still alive.
  pool_.reset();

  // 3. Finally, clean up the remote client and local store.
  remote_client_.reset();
  store_.reset();
}

void Engine::set_remote_client(std::unique_ptr<RemoteL3KVClient> client) {
  remote_client_ = std::move(client);
  auto replication_cb = [this](const std::string& key, const std::string& payload) {
      this->broadcast_replication(key, payload, this->resolver_.get_local_cluster_id());
  };
  edge_coordinator_ = std::make_unique<EdgeCoordinator>(store_.get(), resolver_, *remote_client_, settings_.node_id, pool_, settings_, replication_cb);
}

bool Engine::enable_cdc(const std::string& endpoint, size_t max_queue_size, int sndhwm) {
  if (!cdc_bus_) {
      cdc_bus_ = std::make_unique<CdcBus>(max_queue_size, sndhwm);
  }
  const bool ok = cdc_bus_->start(endpoint);
  cdc_enabled_.store(ok, std::memory_order_release);
  return ok;
}

void Engine::disable_cdc() {
  cdc_enabled_.store(false, std::memory_order_release);
  if (cdc_bus_) {
      cdc_bus_->stop();
  }
}

size_t Engine::get_cache_shard(uint64_t id) {
    return std::hash<uint64_t>{}(id) % settings_.node_cache_shards;
}

void Engine::invalidate_node_cache(uint64_t id) {
    cache_epoch_.fetch_add(1, std::memory_order_relaxed);
    if (!has_cached_nodes_.load(std::memory_order_relaxed)) {
        return;
    }
    size_t h = get_cache_shard(id);
    auto& shard = *cache_shards_[h];
    if (shard.count.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(shard.mutex);
    if (auto it = shard.map.find(id); it != shard.map.end()) {
        shard.lru.erase(it->second.lru_it);
        shard.map.erase(it);
        shard.count.store(shard.map.size(), std::memory_order_relaxed);
    }
}

Query Engine::query() { return Query(this); }

const std::shared_ptr<Node>& Engine::get_node(uint64_t id) {
  thread_local const Engine* tl_last_engine = nullptr;
  thread_local uint64_t tl_engine_instance_id = 0;
  thread_local uint64_t tl_epoch = 0;
  thread_local uint64_t tl_last_id = UINT64_MAX;
  thread_local std::shared_ptr<Node> tl_last_node;

  uint64_t curr_epoch = cache_epoch_.load(std::memory_order_relaxed);
  if (tl_last_engine == this && tl_engine_instance_id == engine_instance_id_ &&
      tl_last_node && tl_last_id == id && tl_epoch == curr_epoch) {
      return tl_last_node;
  }

  size_t h = get_cache_shard(id);
  auto& shard = *cache_shards_[h];

  std::lock_guard<std::mutex> lock(shard.mutex);
  if (auto it = shard.map.find(id); it != shard.map.end()) {
    // O(1) zero-allocation LRU update
    if (shard.lru.begin() != it->second.lru_it) {
        shard.lru.splice(shard.lru.begin(), shard.lru, it->second.lru_it);
    }
    tl_last_engine = this;
    tl_engine_instance_id = engine_instance_id_;
    tl_epoch = curr_epoch;
    tl_last_id = id;
    tl_last_node = it->second.node;
    return tl_last_node;
  }

  if (shard.map.size() >= settings_.node_cache_size_per_shard && !shard.lru.empty()) {
      uint64_t victim = shard.lru.back();
      shard.map.erase(victim);
      shard.lru.pop_back();
  }
  shard.lru.push_front(id);
  auto node = std::make_shared<Node>(this, id);
  shard.map[id] = {node, shard.lru.begin()};
  shard.count.store(shard.map.size(), std::memory_order_relaxed);
  has_cached_nodes_.store(true, std::memory_order_relaxed);
  metrics_.cache_misses.fetch_add(1, std::memory_order_relaxed);
  tl_last_engine = this;
  tl_engine_instance_id = engine_instance_id_;
  tl_epoch = curr_epoch;
  tl_last_id = id;
  tl_last_node = node;
  return tl_last_node;
}

const std::shared_ptr<Node>& Engine::get_node(std::string_view uuid) {
    return get_node(resolver_.parse_uuid(uuid));
}

void Engine::swizzle_node(uint64_t id, std::shared_ptr<Node> ptr) {
  size_t h = get_cache_shard(id);
  auto& shard = *cache_shards_[h];

  std::lock_guard<std::mutex> lock(shard.mutex);
  if (auto it = shard.map.find(id); it != shard.map.end()) {
      it->second.node = ptr;
      if (shard.lru.begin() != it->second.lru_it) {
          shard.lru.splice(shard.lru.begin(), shard.lru, it->second.lru_it);
      }
      metrics_.cache_hits.fetch_add(1, std::memory_order_relaxed);
  } else {
      if (shard.map.size() >= settings_.node_cache_size_per_shard && !shard.lru.empty()) {
          uint64_t victim = shard.lru.back();
          shard.map.erase(victim);
          shard.lru.pop_back();
      }
      shard.lru.push_front(id);
      shard.map[id] = {ptr, shard.lru.begin()};
      shard.count.store(shard.map.size(), std::memory_order_relaxed);
  }
}

std::shared_ptr<Node> Engine::get_swizzled(uint64_t id) {
  size_t h = get_cache_shard(id);
  auto& shard = *cache_shards_[h];

  std::lock_guard<std::mutex> lock(shard.mutex);
  if (auto it = shard.map.find(id); it != shard.map.end()) {
    shard.lru.splice(shard.lru.begin(), shard.lru, it->second.lru_it);
    metrics_.cache_hits.fetch_add(1, std::memory_order_relaxed);
    return it->second.node;
  }
  metrics_.cache_misses.fetch_add(1, std::memory_order_relaxed);
  return nullptr;
}

void Engine::swizzle_node(uint64_t id, const std::string& payload) {
  auto node = get_node(id);
  if (node) {
    node->hydrate(payload);
  }
}

std::vector<std::shared_ptr<Node>> Engine::fetch_nodes(const std::vector<uint64_t>& ids, uint32_t principal_id) {
  if (ids.empty()) return {};

  std::vector<std::shared_ptr<Node>> result(ids.size());

  get_thread_pool().parallel_for(0, ids.size(), [&](size_t first, size_t last) {
    for (size_t i = first; i < last; ++i) {
      uint64_t id = ids[i];
      auto node = get_node(id);
      if (node) {
        if (node->try_load_local(principal_id)) {
          result[i] = std::move(node);
        } else if (!resolver_.is_local(id)) {
          result[i] = std::move(node);
        }
      }
    }
  });

  std::unordered_map<lite3::NodeID, std::vector<uint64_t>> remote_requests;
  for (size_t i = 0; i < ids.size(); ++i) {
    auto& node = result[i];
    if (node && !node->is_loaded()) {
      lite3::NodeID owner = resolver_.get_node_owner(ids[i]);
      if (owner != resolver_.get_local_node_id()) {
        remote_requests[owner].push_back(ids[i]);
      }
    }
  }

  if (remote_requests.empty()) return result;

  std::vector<std::pair<lite3::NodeID, std::future<std::unordered_map<uint64_t, std::string>>>> futures;
  for (auto& [owner, batch] : remote_requests) {
    futures.push_back({owner, remote_client_->get_nodes_batch_async(owner, batch, principal_id)});
  }

  for (auto& pair : futures) {
    try {
      auto batch_results = pair.second.get();
      for (auto& [id, payload] : batch_results) {
        swizzle_node(id, payload);
      }
    } catch (...) {}
  }

  for (size_t i = 0; i < ids.size(); ++i) {
    if (result[i] && !result[i]->is_loaded()) {
      auto refreshed = get_node(ids[i]);
      result[i] = (refreshed && refreshed->is_loaded()) ? std::move(refreshed) : nullptr;
    }
  }

  return result;
}

std::vector<std::shared_ptr<Node>> Engine::get_nodes_by_prefix(const std::string& prefix, uint32_t principal_id) {
  auto keys = store_->get_prefix_keys_all_shards(prefix, "", settings_.prefix_scan_limit);
  std::vector<uint64_t> ids;
  ids.reserve(keys.size());
  for (auto& k : keys) {
      if (k.starts_with("n:{") && k.ends_with("}") && k.size() > 4) {
          std::string_view hex_sv(k.data() + 3, k.size() - 4);
          uint64_t parsed_id = 0;
          auto [ptr, ec] = std::from_chars(hex_sv.data(), hex_sv.data() + hex_sv.size(), parsed_id, 16);
          if (ec == std::errc{} && ptr == hex_sv.data() + hex_sv.size()) {
              ids.push_back(parsed_id);
          }
      }
  }
  return fetch_nodes(ids, principal_id);
}

std::vector<std::pair<std::string, lite3cpp::Buffer>> Engine::scan_kv_prefix(
    const std::string& prefix,
    const std::string& start_key,
    size_t limit,
    uint32_t principal_id) {
    return store_->scan_prefix_kv(prefix, start_key, limit, principal_id);
}

void Engine::put_node(uint64_t id, std::string payload) {
  // if(0) std::fprintf(stderr, "[Engine] put_node %016llx: payload_size=%zu\n", (unsigned long long)id, payload.size());
  lite3::NodeID owner = resolver_.get_node_owner(id);
  
  if (owner != resolver_.get_local_node_id()) {
    invalidate_node_cache(id);
    try {
        remote_client_->put_node_async(owner, id, payload);
        return;
    } catch (const std::exception& e) {
        if(0) std::fprintf(stderr, "[Engine::put_node] Remote RPC Failed: %s\n", e.what()); //std::fflush(stderr);
    }
  }

  const uint8_t* ptr = reinterpret_cast<const uint8_t*>(payload.data());
  std::string binary_payload;
  auto ts = hlc_.now();

  if (payload.size() >= sizeof(lite3cpp::PackedNodeLayout) && (ptr[0] == 0x06 || ptr[0] == 0x07)) {
      try {
          lite3cpp::Buffer buf(ptr, payload.size());
          ts.write_to_buffer(buf, 0, "_hlc");
          binary_payload = std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
      } catch (...) {
          binary_payload = std::move(payload);
      }
  } else {
      try {
          lite3cpp::Buffer buf = lite3cpp::lite3_json::from_json_string(payload.empty() ? "{}" : payload);
          ts.write_to_buffer(buf, 0, "_hlc");
          binary_payload = std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
      } catch (...) {
          binary_payload = std::move(payload);
      }
  }

  std::string key = std::string(KeyBuilder::node_key(id));
  if (has_active_prefixes_.load(std::memory_order_acquire)) [[unlikely]] {
      if (auto active_type = resolve_active_type(key)) {
          lite3cpp::BufferView new_view;
          if (binary_payload.size() >= sizeof(lite3cpp::PackedNodeLayout)) {
              new_view = lite3cpp::BufferView(
                  reinterpret_cast<const uint8_t*>(binary_payload.data()), binary_payload.size());
          }
          {
              std::lock_guard<std::mutex> rmw_lock(node_rmw_locks_[id % node_rmw_locks_.size()]);
              dendron::EvalFrame frame;
              auto vr = active_type->validate(new_view, frame);
              if (!vr.ok) {
                  throw std::runtime_error("ActiveType validation failed for key " + key +
                                           " (" + vr.check_name + "): " + vr.detail);
              }
              auto existing_blob = store_->get_blob(key, INTERNAL_UID);
              if (existing_blob) {
                  auto bv = existing_blob->view();
                  if (bv.size() < sizeof(lite3cpp::PackedNodeLayout)) {
                      throw std::runtime_error("Existing stored blob is malformed or truncated for key " + key);
                  }
                  lite3cpp::BufferView old_view(bv.data(), bv.size());
                  lite3cpp::Buffer migrated_buf;
                  lite3cpp::BufferView cur_old_view;
                  auto mig_res = maybe_migrate_old_view(
                      *active_type, active_types_, old_view, migrated_buf, frame, {}, cur_old_view);
                  if (!mig_res.ok) {
                      throw std::runtime_error("ActiveType migration failed for key " + key +
                                               " (" + mig_res.check_name + "): " + mig_res.detail);
                  }
                  auto gr = active_type->can_transition(cur_old_view, new_view, frame);
                  if (!gr.ok) {
                      throw std::runtime_error("ActiveType transition guard failed for key " + key +
                                               " (" + gr.check_name + "): " + gr.detail);
                  }
              }
              store_->put(key, binary_payload);
          }
          broadcast_replication(key, binary_payload, resolver_.get_local_cluster_id());
          if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
              GraphCdcEvent ev;
              ev.op = GraphCdcOp::NODE_PUT;
              ev.hlc = ts;
              ev.node_id = id;
              ev.key = key;
              ev.payload = binary_payload;
              cdc_bus_->publish(std::move(ev));
          }
          invalidate_node_cache(id);
          return;
      }
  }

  broadcast_replication(key, binary_payload, resolver_.get_local_cluster_id());

  const bool want_cdc = cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_ != nullptr;
  GraphCdcEvent cdc_ev;
  if (want_cdc) [[unlikely]] {
      cdc_ev.op = GraphCdcOp::NODE_PUT;
      cdc_ev.hlc = ts;
      cdc_ev.node_id = id;
      cdc_ev.key = key;
      cdc_ev.payload = binary_payload;
  }

  {
      std::lock_guard<std::mutex> rmw_lock(node_rmw_locks_[id % node_rmw_locks_.size()]);
      store_->put(std::move(key), std::move(binary_payload));
  }

  if (want_cdc) [[unlikely]] {
      cdc_bus_->publish(std::move(cdc_ev));
  }

  invalidate_node_cache(id);
}

void Engine::put_node(std::string_view uuid, std::string payload) {
    put_node(resolver_.parse_uuid(uuid), std::move(payload));
}

void Engine::replicate_key(const std::string& key, std::string payload, uint16_t origin_cluster_id) {
    if (key.starts_with("e:out:") || key.starts_with("e:in:")) {
        has_legacy_kv_edges_.store(true, std::memory_order_relaxed);
    }
    if (key.starts_with("sys:")) {
        store_->put(key, std::move(payload));
        return;
    }

    try {
        // Extract node ID from key format: n:{id} or e:out:{id}:... or e:in:{id}:...
        size_t start = key.find('{');
        size_t end = key.find('}', start);
        
        if (start == std::string::npos || end == std::string::npos) {
          store_->put(key, payload);
          return;
        }

        uint64_t id = 0;
        lite3::NodeID owner;
        {
          std::string_view id_sv(key.data() + start + 1, end - start - 1);
          auto [ptr, ec] = std::from_chars(id_sv.data(), id_sv.data() + id_sv.size(), id, 16);
          if (ec != std::errc{} || ptr != id_sv.data() + id_sv.size()) {
            store_->put(key, payload);
            return;
          }
          owner = resolver_.get_local_shard_owner(id);

          if (owner != resolver_.get_local_node_id()) {
            remote_client_->replicate_async(owner, key, payload, origin_cluster_id);
            return;
          }
        }

        // Conflict Resolution: Last-Writer-Wins using HLC
        std::string binary_payload;
        try {
            lite3cpp::Buffer owned_in_buf;
            lite3cpp::BufferView in_view;
            bool is_binary = false;
            const uint8_t* in_ptr = reinterpret_cast<const uint8_t*>(payload.data());
            if (payload.size() >= sizeof(lite3cpp::PackedNodeLayout) && (in_ptr[0] == 0x06 || in_ptr[0] == 0x07)) {
                in_view = lite3cpp::BufferView(in_ptr, payload.size());
                is_binary = true;
                binary_payload = payload;
            }
            if (!is_binary) {
                try {
                    owned_in_buf = lite3cpp::lite3_json::from_json_string(payload);
                    in_view = owned_in_buf.view();
                    binary_payload = std::string(reinterpret_cast<const char*>(in_view.data()), in_view.size());
                } catch (...) {
                    binary_payload = payload;
                }
            }

            HLCTimestamp remote_ts = HLCTimestamp::read_from_buffer(in_view, 0, "_hlc");
            if (remote_ts.wall_time == 0) {
                remote_ts = HLCTimestamp::read_from_buffer(in_view, 0, "ts");
            }
            if (remote_ts.wall_time > 0) {
                hlc_.update(remote_ts);

                auto local_blob = store_->get_blob(key);
                if (local_blob && local_blob->view().size() >= sizeof(lite3cpp::PackedNodeLayout)) {
                    auto lv = local_blob->view();
                    lite3cpp::BufferView local_data(lv.data(), lv.size());
                    HLCTimestamp local_ts = HLCTimestamp::read_from_buffer(local_data, 0, "_hlc");
                    if (local_ts.wall_time == 0) {
                        local_ts = HLCTimestamp::read_from_buffer(local_data, 0, "ts");
                    }
                    if (local_ts.wall_time > 0 && !(remote_ts > local_ts)) {
                        // Stale update, ignore
                        return;
                    }
                }
            }
        } catch (...) {
            binary_payload = payload;
        }

        store_->put(key, std::move(binary_payload));

        if (key.starts_with("n:{")) {
            invalidate_node_cache(id);
        }
    } catch (...) {
        store_->put(key, std::move(payload));
    }
}

void Engine::broadcast_replication(const std::string& key, const std::string& payload, uint16_t origin_cluster_id) {
    // Loop Prevention: Only nodes in the cluster that originated the write should broadcast to remote clusters.
    if (origin_cluster_id != resolver_.get_local_cluster_id()) {
        return;
    }

    auto remote_clusters = resolver_.get_remote_cluster_ids();
    for (auto cluster_id : remote_clusters) {
        remote_client_->replicate_async(cluster_id, key, payload, origin_cluster_id);
    }
}

void Engine::put_system_key(const std::string& key, const std::string& payload, uint32_t principal_id) {
    // Authorization: only ADMIN can write system keys
    if (principal_id != ADMIN_UID) {
        throw std::runtime_error("Unauthorized: Only ADMIN can modify system metadata");
    }
    if (key.starts_with("e:out:") || key.starts_with("e:in:")) {
        has_legacy_kv_edges_.store(true, std::memory_order_relaxed);
    }

    // System keys (sys:) are special. We want them on ALL nodes eventually.
    // We broadcast to all known peers (local and remote)
    auto peers = resolver_.get_all_node_ids();
    for (auto node_id : peers) {
        if (node_id != resolver_.get_local_node_id()) {
            remote_client_->replicate_async(node_id, key, payload, resolver_.get_local_cluster_id());
        }
    }
    
    store_->put(key, payload);
    if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
        GraphCdcEvent ev;
        ev.op = GraphCdcOp::KV_PUT;
        ev.hlc = hlc_.now();
        ev.key = key;
        ev.payload = payload;
        cdc_bus_->publish(std::move(ev));
    }
}

void Engine::del_node(uint64_t id) {
  lite3::NodeID owner = resolver_.get_node_owner(id);
  
  if (owner != resolver_.get_local_node_id()) {
    // Phase 5 Pending: Remote del_node RPC
    invalidate_node_cache(id);
    return;
  }

  std::string key = std::string(KeyBuilder::node_key(id));
  {
      std::lock_guard<std::mutex> rmw_lock(node_rmw_locks_[id % node_rmw_locks_.size()]);
      store_->del(key);
  }

  auto hlc_ts = hlc_.now();
  std::vector<AdjacencyStore::IncidentEdgeRecord> removed;
  {
    std::unique_lock<std::shared_mutex> edge_lock(edge_global_mu_);
    removed = adjacency_store_.remove_vertex(id);
    if (edge_wal_ && !removed.empty()) {
      std::vector<EdgeMutationOp> del_ops;
      del_ops.reserve(removed.size());
      for (const auto& rec : removed) {
        del_ops.push_back(EdgeMutationOp{
            .src_id = rec.src_id,
            .dst_id = rec.dst_id,
            .hlc_timestamp = hlc_ts.wall_time,
            .label_id = rec.label_id,
            .flags = EdgeMutationOp::OP_DELETE,
            .weight = rec.weight
        });
      }
      edge_wal_->append_batch(del_ops);
    }
  }

  for (const auto& rec : removed) {
    if ((rec.flags & PackedEdge::FLAG_HAS_PROPERTIES) != 0 ||
        !resolver_.is_local(rec.src_id) ||
        !resolver_.is_local(rec.dst_id) ||
        resolver_.has_remote_clusters()) {
      std::string lbl(label_registry_.get_label(rec.label_id));
      if (!lbl.empty()) {
        edge_coordinator_->atomic_del_edge(rec.src_id, lbl, static_cast<double>(rec.weight), rec.dst_id).get();
      }
    }
    if (rec.src_id != id) invalidate_node_cache(rec.src_id);
    if (rec.dst_id != id) invalidate_node_cache(rec.dst_id);
  }

  if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
    for (const auto& rec : removed) {
      GraphCdcEvent eev;
      eev.op = GraphCdcOp::EDGE_DEL;
      eev.hlc = hlc_ts;
      eev.src_id = rec.src_id;
      eev.dst_id = rec.dst_id;
      eev.label = std::string(label_registry_.get_label(rec.label_id));
      eev.weight = static_cast<double>(rec.weight);
      cdc_bus_->publish(std::move(eev));
    }
    GraphCdcEvent nev;
    nev.op = GraphCdcOp::NODE_DEL;
    nev.hlc = hlc_ts;
    nev.node_id = id;
    nev.key = key;
    cdc_bus_->publish(std::move(nev));
  }

  invalidate_node_cache(id);
}

void Engine::flush() {
  if (edge_wal_) {
      edge_wal_->flush();
  }
  if (!dict_path_.empty()) {
      label_registry_.persist();
  }
  store_->wait_all_shards();
  store_->flush();
}

void Engine::compact_wal() {
  if (store_) {
      store_->compact_wal();
  }
  if (edge_wal_) {
      edge_wal_->compact(adjacency_store_);
  }
  if (!dict_path_.empty()) {
      label_registry_.persist();
  }
}

std::string Engine::format_weight(double weight) {
  return std::string(KeyBuilder::format_weight(weight));
}

void Engine::add_edge(uint64_t src_id, std::string_view label,
                      double weight, uint64_t dst_id,
                      std::string_view payload) {
  uint16_t lid = label_registry_.get_or_register(label);
  auto hlc_ts = hlc_.now();
  const bool has_props = !payload.empty() && payload != "{}";
  uint16_t flags = PackedEdge::FLAG_ACTIVE | (has_props ? PackedEdge::FLAG_HAS_PROPERTIES : 0);
  {
      std::shared_lock<std::shared_mutex> global_lk(edge_global_mu_);
      std::lock_guard<std::mutex> op_lk(edge_op_locks_[edge_stripe(src_id, dst_id)]);
      bool inserted = adjacency_store_.add_edge(src_id, dst_id, lid, static_cast<float>(weight), flags, 0, hlc_ts.wall_time);
      if (edge_wal_ && (inserted || has_props)) {
          EdgeMutationOp op{src_id, dst_id, hlc_ts.wall_time, lid, flags, static_cast<float>(weight)};
          edge_wal_->append(op);
      }
  }
  if (__builtin_expect(has_props || !resolver_.is_local(src_id) || !resolver_.is_local(dst_id) || resolver_.has_remote_clusters(), 0)) {
      edge_coordinator_->atomic_put_edge(src_id, std::string(label), weight, dst_id, std::string(payload)).get();
  }
  
  if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
      GraphCdcEvent ev;
      ev.op = GraphCdcOp::EDGE_PUT;
      ev.hlc = hlc_ts;
      ev.src_id = src_id;
      ev.dst_id = dst_id;
      ev.label.assign(label.data(), label.size());
      ev.weight = weight;
      if (has_props) {
          ev.payload.assign(payload.data(), payload.size());
      }
      cdc_bus_->publish(std::move(ev));
  }

  // Cache Invalidation
  if (has_cached_nodes_.load(std::memory_order_relaxed)) {
      invalidate_node_cache(src_id);
      invalidate_node_cache(dst_id);
  }
}

void Engine::add_edge(std::string_view src_uuid, std::string_view label,
                      double weight, std::string_view dst_uuid,
                      std::string_view payload) {
    add_edge(resolver_.parse_uuid(src_uuid), label, weight, resolver_.parse_uuid(dst_uuid), payload);
}

void Engine::del_edge(uint64_t src_id, std::string_view label,
                      double weight, uint64_t dst_id) {
  uint16_t lid = label_registry_.get_or_register(label);
  auto hlc_ts = hlc_.now();
  uint16_t removed_flags = 0;
  float removed_weight = static_cast<float>(weight);
  bool deleted = false;
  {
      std::shared_lock<std::shared_mutex> global_lk(edge_global_mu_);
      std::lock_guard<std::mutex> op_lk(edge_op_locks_[edge_stripe(src_id, dst_id)]);
      deleted = adjacency_store_.del_edge(src_id, dst_id, lid, static_cast<float>(weight), &removed_flags, &removed_weight);
      if (edge_wal_ && deleted) {
          EdgeMutationOp op{src_id, dst_id, hlc_ts.wall_time, lid, EdgeMutationOp::OP_DELETE, removed_weight};
          edge_wal_->append(op);
      }
  }
  if ((removed_flags & PackedEdge::FLAG_HAS_PROPERTIES) != 0 ||
      !deleted ||
      !resolver_.is_local(src_id) ||
      !resolver_.is_local(dst_id) ||
      resolver_.has_remote_clusters()) {
      edge_coordinator_->atomic_del_edge(src_id, std::string(label), weight, dst_id).get();
  }

  if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
      GraphCdcEvent ev;
      ev.op = GraphCdcOp::EDGE_DEL;
      ev.hlc = hlc_ts;
      ev.src_id = src_id;
      ev.dst_id = dst_id;
      ev.label.assign(label.data(), label.size());
      ev.weight = static_cast<double>(removed_weight);
      cdc_bus_->publish(std::move(ev));
  }

  // Cache Invalidation
  if (has_cached_nodes_.load(std::memory_order_relaxed)) {
      invalidate_node_cache(src_id);
      invalidate_node_cache(dst_id);
  }
}

namespace {

struct StagedKvEntry {
    bool is_delete{false};
    std::string value;
};

struct StagedKvBatch {
    std::vector<std::string> keys;
    std::vector<StagedKvEntry> entries;
    std::unordered_map<std::string, size_t> index;

    void reserve(size_t n) {
        keys.reserve(n);
        entries.reserve(n);
        index.reserve(n);
    }

    void stage_put(std::string_view key, std::string_view val) {
        std::string kstr(key);
        if (auto it = index.find(kstr); it != index.end()) {
            auto& entry = entries[it->second];
            entry.is_delete = false;
            entry.value.assign(val.data(), val.size());
        } else {
            const size_t idx = entries.size();
            keys.push_back(kstr);
            index.emplace(std::move(kstr), idx);
            entries.push_back({false, std::string(val)});
        }
    }

    void stage_del(std::string_view key) {
        std::string kstr(key);
        if (auto it = index.find(kstr); it != index.end()) {
            auto& entry = entries[it->second];
            entry.is_delete = true;
            entry.value.clear();
        } else {
            const size_t idx = entries.size();
            keys.push_back(kstr);
            index.emplace(std::move(kstr), idx);
            entries.push_back({true, {}});
        }
    }

    bool is_live_staged(const std::string& k) const {
        auto it = index.find(k);
        return it != index.end() && !entries[it->second].is_delete;
    }
};

enum class StagedEdgeKind : uint8_t { AddEdge, DelEdge, DelNode };

struct StagedEdgeOp {
    StagedEdgeKind kind;
    uint64_t src;
    uint64_t dst;
    uint16_t label_id;
    float weight;
    uint64_t timestamp;
    bool has_props;
};

lite3cpp::Buffer decode_staged_node_buffer(const StagedKvEntry& staged) {
    lite3cpp::Buffer nbuf;
    if (staged.is_delete) {
        nbuf.init_object();
    } else if (l3kv::is_json_payload(staged.value)) {
        try {
            nbuf = lite3cpp::lite3_json::from_json_string(staged.value);
        } catch (...) {
            nbuf.init_object();
        }
    } else if (staged.value.size() >= sizeof(lite3cpp::PackedNodeLayout)) {
        nbuf = lite3cpp::Buffer(reinterpret_cast<const uint8_t*>(staged.value.data()), staged.value.size());
    } else {
        nbuf.init_object();
    }
    return nbuf;
}

lite3cpp::Buffer build_edge_props_buffer(std::string_view value, bool has_props) {
    using namespace lite3cpp::literals;
    lite3cpp::Buffer ebuf;
    ebuf.init_object();
    if (!has_props) return ebuf;

    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(value.data());
    const bool is_packed = value.size() >= sizeof(lite3cpp::PackedNodeLayout) && (ptr[0] == 0x06 || ptr[0] == 0x07);
    try {
        lite3cpp::Buffer owned_props;
        lite3cpp::BufferView props_view;
        if (is_packed) {
            props_view = lite3cpp::BufferView(ptr, value.size());
        } else {
            owned_props = lite3cpp::lite3_json::from_json_string(value);
            props_view = owned_props.view();
        }
        size_t props_ofs = ebuf.set_obj(0, "props"_hk);
        copy_batch_edge_props(props_view, 0, ebuf, props_ofs);
    } catch (...) {
        ebuf.set_str(0, "props"_hk, value);
    }
    return ebuf;
}

void commit_staged_kv_batch(l3kv::Engine& store, const StagedKvBatch& kv) {
    using namespace lite3cpp::literals;
    if (kv.entries.empty()) return;

    const auto now = store.get_clock().now();
    std::string meta_put_bytes;
    std::string meta_del_bytes;
    {
        lite3cpp::Buffer mbuf(160);
        mbuf.init_object();
        mbuf.set_i64(0, "ts"_hk, now.wall_time);
        mbuf.set_i64(0, "l"_hk, now.logical);
        mbuf.set_i64(0, "n"_hk, now.node_id);
        meta_put_bytes.assign(reinterpret_cast<const char*>(mbuf.data()), mbuf.size());
        mbuf.set_bool(0, "tombstone"_hk, true);
        meta_del_bytes.assign(reinterpret_cast<const char*>(mbuf.data()), mbuf.size());
    }
    const std::string_view meta_put_sv(meta_put_bytes);
    const std::string_view meta_del_sv(meta_del_bytes);

    std::vector<std::string> meta_keys;
    meta_keys.reserve(kv.entries.size());
    for (const auto& k : kv.keys) {
        meta_keys.emplace_back(KeyBuilder::meta_key(k));
    }

    std::vector<l3kv::BatchOp> wal_batch;
    wal_batch.reserve(kv.entries.size() * 2);
    std::map<size_t, l3kv::Engine::ShardMutation> shard_works;

    for (size_t i = 0; i < kv.entries.size(); ++i) {
        const std::string& key = kv.keys[i];
        const std::string& mkey = meta_keys[i];
        const auto& entry = kv.entries[i];

        const size_t k_shard = store.get_routing_shard(key);
        const size_t m_shard = store.get_routing_shard(mkey);

        if (entry.is_delete) {
            wal_batch.push_back({l3kv::WalOp::DELETE_, key, ""});
            wal_batch.push_back({l3kv::WalOp::PUT, mkey, meta_del_sv});
            shard_works[k_shard].dels.push_back(key);
            shard_works[m_shard].puts.emplace_back(mkey, meta_del_bytes);
        } else {
            wal_batch.push_back({l3kv::WalOp::PUT, key, entry.value});
            wal_batch.push_back({l3kv::WalOp::PUT, mkey, meta_put_sv});
            shard_works[k_shard].puts.emplace_back(key, entry.value);
            shard_works[m_shard].puts.emplace_back(mkey, meta_put_bytes);
        }
    }

    store.apply_batch_mutations(wal_batch, std::move(shard_works));
}

template <size_t N>
std::vector<AdjacencyStore::IncidentEdgeRecord> apply_staged_edge_ops(
    const std::vector<StagedEdgeOp>& ops,
    AdjacencyStore& adj,
    BinaryEdgeWAL* edge_wal,
    std::shared_mutex& edge_global_mu,
    std::array<std::mutex, N>& edge_op_locks,
    const std::function<size_t(uint64_t, uint64_t)>& stripe_fn,
    std::vector<uint64_t>& nodes_to_invalidate) {
    std::vector<AdjacencyStore::IncidentEdgeRecord> extra_prop_dels;
    if (ops.empty()) return extra_prop_dels;

    bool has_del_node = false;
    std::array<size_t, 64> stripes_buf;
    size_t num_stripes = 0;
    std::vector<size_t> extra_stripes;
    for (const auto& op : ops) {
        if (op.kind == StagedEdgeKind::DelNode) {
            has_del_node = true;
            break;
        }
        size_t st = stripe_fn(op.src, op.dst);
        if (num_stripes < stripes_buf.size()) {
            stripes_buf[num_stripes++] = st;
        } else {
            if (extra_stripes.empty()) {
                extra_stripes.assign(stripes_buf.begin(), stripes_buf.end());
            }
            extra_stripes.push_back(st);
        }
    }

    std::unique_lock<std::shared_mutex> global_uniq;
    std::shared_lock<std::shared_mutex> global_shared;
    std::vector<std::unique_lock<std::mutex>> op_locks;
    if (has_del_node) {
        global_uniq = std::unique_lock<std::shared_mutex>(edge_global_mu);
    } else {
        global_shared = std::shared_lock<std::shared_mutex>(edge_global_mu);
        if (!extra_stripes.empty()) {
            std::sort(extra_stripes.begin(), extra_stripes.end());
            extra_stripes.erase(std::unique(extra_stripes.begin(), extra_stripes.end()), extra_stripes.end());
            op_locks.reserve(extra_stripes.size());
            for (size_t st : extra_stripes) op_locks.emplace_back(edge_op_locks[st]);
        } else {
            std::sort(stripes_buf.begin(), stripes_buf.begin() + num_stripes);
            num_stripes = static_cast<size_t>(
                std::unique(stripes_buf.begin(), stripes_buf.begin() + num_stripes) - stripes_buf.begin());
            op_locks.reserve(num_stripes);
            for (size_t i = 0; i < num_stripes; ++i) op_locks.emplace_back(edge_op_locks[stripes_buf[i]]);
        }
    }

    std::vector<EdgeMutationOp> wal_ops;
    if (edge_wal) wal_ops.reserve(ops.size());

    for (const auto& op : ops) {
        if (op.kind == StagedEdgeKind::AddEdge) {
            uint16_t flags = PackedEdge::FLAG_ACTIVE | (op.has_props ? PackedEdge::FLAG_HAS_PROPERTIES : 0);
            bool inserted = adj.add_edge(op.src, op.dst, op.label_id, op.weight, flags, 0, op.timestamp);
            if (edge_wal && (inserted || op.has_props)) {
                wal_ops.push_back(EdgeMutationOp{op.src, op.dst, op.timestamp, op.label_id, flags, op.weight});
            }
        } else if (op.kind == StagedEdgeKind::DelEdge) {
            uint16_t rflags = 0;
            float rweight = op.weight;
            bool deleted = adj.del_edge(op.src, op.dst, op.label_id, op.weight, &rflags, &rweight);
            if (edge_wal && deleted) {
                wal_ops.push_back(EdgeMutationOp{op.src, op.dst, op.timestamp, op.label_id, EdgeMutationOp::OP_DELETE, rweight});
            }
        } else if (op.kind == StagedEdgeKind::DelNode) {
            for (const auto& rec : adj.remove_vertex(op.src)) {
                nodes_to_invalidate.push_back(rec.src_id);
                nodes_to_invalidate.push_back(rec.dst_id);
                if (edge_wal) {
                    wal_ops.push_back(EdgeMutationOp{rec.src_id, rec.dst_id, op.timestamp, rec.label_id, EdgeMutationOp::OP_DELETE, rec.weight});
                }
                if ((rec.flags & PackedEdge::FLAG_HAS_PROPERTIES) != 0) {
                    extra_prop_dels.push_back(rec);
                }
            }
        }
    }

    if (edge_wal && !wal_ops.empty()) {
        edge_wal->append_batch(wal_ops);
    }
    return extra_prop_dels;
}

} // namespace

bool Engine::apply_batch(const lite3cpp::Buffer& buffer, uint32_t principal_id) {
    using namespace lite3cpp::literals;
    if (buffer.size() < sizeof(lite3cpp::PackedNodeLayout)) return true;
    const lite3cpp::BufferView bv = buffer.view();
    auto arr_ofs_opt = bv.try_get_arr(0, "m"_hk);
    if (!arr_ofs_opt) return true;
    const size_t arr_ofs = *arr_ofs_opt;
    const size_t count = bv.arr_size(arr_ofs);
    if (count == 0) return true;

    try {
        std::vector<MutationItem> items;
        items.reserve(count);
        uint64_t node_stripe_mask = 0;

        for (auto it = bv.begin(arr_ofs), end = bv.end(arr_ofs); it != end; ++it) {
            if (it->value_type != lite3cpp::Type::Object) continue;
            const size_t item_ofs = it->value_offset + 1;
            if (item_ofs + sizeof(lite3cpp::PackedNodeLayout) > buffer.size()) continue;

            MutationItem item = MutationBatch::read_item_at_offset(buffer, item_ofs);
            if (item.op == MutationOp::PutNode || item.op == MutationOp::DelNode || item.op == MutationOp::IncNodeInt) {
                node_stripe_mask |= (1ULL << (item.src % node_rmw_locks_.size()));
            }
            items.push_back(item);
        }
        if (items.empty()) return true;

        std::array<std::unique_lock<std::mutex>, 64> rmw_locks;
        size_t num_rmw_locks = 0;
        for (uint64_t mask = node_stripe_mask; mask != 0; mask &= (mask - 1)) {
            const unsigned s = static_cast<unsigned>(std::countr_zero(mask));
            rmw_locks[num_rmw_locks++] = std::unique_lock<std::mutex>(node_rmw_locks_[s]);
        }

        std::vector<uint64_t> nodes_to_invalidate;
        nodes_to_invalidate.reserve(items.size());
        const auto edge_hlc = hlc_.now();
        const bool is_privileged = (principal_id == INTERNAL_UID || principal_id == ADMIN_UID || principal_id == 0);

        auto require_write_perm = [&](std::string_view key) {
            if (is_privileged) return;
            auto perm = store_->credentials().check_permission(principal_id, key);
            if (!(perm & l3kv::Permission::WRITE) && !(perm & l3kv::Permission::ADMIN)) {
                throw std::runtime_error("Unauthorized: Access Denied for key " + std::string(key));
            }
        };

        auto store_has_live_key = [&](std::string_view key) -> bool {
            auto v = store_->get_view(key);
            return v != nullptr && v->buf_.size() > 0;
        };

        StagedKvBatch kv;
        kv.reserve(items.size() * 2);
        auto stage_kv_put = [&](std::string_view key, std::string_view val) {
            require_write_perm(key);
            kv.stage_put(key, val);
        };
        auto stage_kv_del = [&](std::string_view key) {
            require_write_perm(key);
            kv.stage_del(key);
        };

        std::vector<StagedEdgeOp> staged_edge_ops;
        staged_edge_ops.reserve(items.size());

        auto stage_del_edge_pair = [&](uint64_t src, uint16_t lid, float weight, uint64_t dst) {
            std::string_view lbl = label_registry_.get_label(lid);
            if (!lbl.empty()) {
                stage_kv_del(KeyBuilder::edge_out_key(src, lbl, weight, dst));
                stage_kv_del(KeyBuilder::edge_in_key(dst, lbl, src));
            }
        };

        for (const MutationItem& item : items) {
            switch (item.op) {
                case MutationOp::PutRaw:
                    if (item.key.starts_with("e:out:") || item.key.starts_with("e:in:")) {
                        has_legacy_kv_edges_.store(true, std::memory_order_relaxed);
                    }
                    stage_kv_put(item.key, item.value);
                    break;
                case MutationOp::CasRaw: {
                    require_write_perm(item.key);
                    auto res = store_->cas_put(std::string(item.key), std::string(item.value),
                                               item.expected_hash, principal_id, item.ttl_ms);
                    if (!res.ok) return false;
                    break;
                }
                case MutationOp::DelRaw:
                    stage_kv_del(item.key);
                    break;
                case MutationOp::PutNode:
                    nodes_to_invalidate.push_back(item.src);
                    stage_kv_put(KeyBuilder::node_key(item.src), item.value);
                    break;
                case MutationOp::IncNodeInt: {
                    nodes_to_invalidate.push_back(item.src);
                    std::string nkey(KeyBuilder::node_key(item.src));
                    require_write_perm(nkey);
                    lite3cpp::Buffer nbuf;
                    if (auto nit = kv.index.find(nkey); nit != kv.index.end()) {
                        nbuf = decode_staged_node_buffer(kv.entries[nit->second]);
                    } else if (auto blob = store_->get_blob(nkey, principal_id);
                               blob && blob->buf_.size() >= sizeof(lite3cpp::PackedNodeLayout)) {
                        nbuf = blob->buf_;
                    } else {
                        nbuf.init_object();
                    }
                    apply_inc_node_int_to_buffer(nbuf, item.key, item.int_delta);
                    stage_kv_put(nkey, std::string_view(reinterpret_cast<const char*>(nbuf.data()), nbuf.size()));
                    break;
                }
                case MutationOp::DelNode: {
                    std::string nkey(KeyBuilder::node_key(item.src));
                    require_write_perm(nkey);
                    nodes_to_invalidate.push_back(item.src);
                    stage_kv_del(nkey);

                    const bool has_remote = resolver_.has_remote_clusters();
                    for (const auto& pe : adjacency_store_.get_outgoing_edges_snapshot(item.src)) {
                        if (pe.has_properties() || has_remote) stage_del_edge_pair(item.src, pe.label_id, pe.weight, pe.target_id);
                    }
                    for (const auto& pe : adjacency_store_.get_incoming_edges_snapshot(item.src)) {
                        if (pe.has_properties() || has_remote) stage_del_edge_pair(pe.target_id, pe.label_id, pe.weight, item.src);
                    }
                    for (const auto& prev_op : staged_edge_ops) {
                        if (prev_op.kind == StagedEdgeKind::AddEdge && (prev_op.has_props || has_remote) &&
                            (prev_op.src == item.src || prev_op.dst == item.src)) {
                            stage_del_edge_pair(prev_op.src, prev_op.label_id, prev_op.weight, prev_op.dst);
                        }
                    }
                    staged_edge_ops.push_back({StagedEdgeKind::DelNode, item.src, 0, 0, 0.0f, edge_hlc.wall_time, false});
                    break;
                }
                case MutationOp::AddEdge: {
                    const bool has_props = !item.value.empty() && item.value != "{}";
                    if (!is_privileged) {
                        require_write_perm(KeyBuilder::edge_out_key(item.src, item.label, item.weight, item.dst));
                        require_write_perm(KeyBuilder::edge_in_key(item.dst, item.label, item.src));
                    }
                    nodes_to_invalidate.push_back(item.src);
                    nodes_to_invalidate.push_back(item.dst);
                    uint16_t lid = label_registry_.get_or_register(item.label);
                    staged_edge_ops.push_back({StagedEdgeKind::AddEdge, item.src, item.dst, lid, static_cast<float>(item.weight), edge_hlc.wall_time, has_props});
                    if (has_props || resolver_.has_remote_clusters()) {
                        lite3cpp::Buffer ebuf = build_edge_props_buffer(item.value, has_props);
                        std::string_view epayload_sv(reinterpret_cast<const char*>(ebuf.data()), ebuf.size());
                        stage_kv_put(KeyBuilder::edge_out_key(item.src, item.label, item.weight, item.dst), epayload_sv);
                        stage_kv_put(KeyBuilder::edge_in_key(item.dst, item.label, item.src), epayload_sv);
                    }
                    break;
                }
                case MutationOp::DelEdge: {
                    std::string_view out_key_sv = KeyBuilder::edge_out_key(item.src, item.label, item.weight, item.dst);
                    std::string_view in_key_sv = KeyBuilder::edge_in_key(item.dst, item.label, item.src);
                    require_write_perm(out_key_sv);
                    require_write_perm(in_key_sv);
                    nodes_to_invalidate.push_back(item.src);
                    nodes_to_invalidate.push_back(item.dst);
                    uint16_t lid = label_registry_.get_or_register(item.label);
                    staged_edge_ops.push_back({StagedEdgeKind::DelEdge, item.src, item.dst, lid, static_cast<float>(item.weight), edge_hlc.wall_time, false});
                    if (resolver_.has_remote_clusters() ||
                        (!kv.index.empty() && (kv.index.contains(std::string(out_key_sv)) || kv.index.contains(std::string(in_key_sv)))) ||
                        store_has_live_key(out_key_sv) || store_has_live_key(in_key_sv)) {
                        stage_kv_del(out_key_sv);
                        stage_kv_del(in_key_sv);
                    }
                    break;
                }
            }
        }

        commit_staged_kv_batch(*store_, kv);

        for (size_t i = 0; i < num_rmw_locks; ++i) {
            rmw_locks[num_rmw_locks - 1 - i].unlock();
        }

        auto extra_prop_dels = apply_staged_edge_ops(
            staged_edge_ops, adjacency_store_, edge_wal_.get(), edge_global_mu_, edge_op_locks_,
            [this](uint64_t a, uint64_t b) { return edge_stripe(a, b); }, nodes_to_invalidate);

        for (const auto& rec : extra_prop_dels) {
            std::string_view lbl = label_registry_.get_label(rec.label_id);
            if (lbl.empty()) continue;
            std::string out_key(KeyBuilder::edge_out_key(rec.src_id, lbl, rec.weight, rec.dst_id));
            std::string in_key(KeyBuilder::edge_in_key(rec.dst_id, lbl, rec.src_id));
            if (!kv.is_live_staged(out_key) && store_has_live_key(out_key)) store_->del(out_key, principal_id);
            if (!kv.is_live_staged(in_key) && store_has_live_key(in_key)) store_->del(in_key, principal_id);
        }

        for (uint64_t nid : nodes_to_invalidate) {
            invalidate_node_cache(nid);
        }

        if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
            for (const MutationItem& item : items) {
                GraphCdcEvent ev;
                ev.hlc = edge_hlc;
                switch (item.op) {
                    case MutationOp::PutNode:
                        ev.op = GraphCdcOp::NODE_PUT;
                        ev.node_id = item.src;
                        ev.key = std::string(KeyBuilder::node_key(item.src));
                        ev.payload.assign(item.value.data(), item.value.size());
                        cdc_bus_->publish(std::move(ev));
                        break;
                    case MutationOp::IncNodeInt: {
                        ev.op = GraphCdcOp::NODE_PUT;
                        ev.node_id = item.src;
                        ev.key = std::string(KeyBuilder::node_key(item.src));
                        if (auto nit = kv.index.find(ev.key); nit != kv.index.end()) {
                            ev.payload = kv.entries[nit->second].value;
                        }
                        cdc_bus_->publish(std::move(ev));
                        break;
                    }
                    case MutationOp::DelNode:
                        ev.op = GraphCdcOp::NODE_DEL;
                        ev.node_id = item.src;
                        ev.key = std::string(KeyBuilder::node_key(item.src));
                        cdc_bus_->publish(std::move(ev));
                        break;
                    case MutationOp::AddEdge:
                        ev.op = GraphCdcOp::EDGE_PUT;
                        ev.src_id = item.src;
                        ev.dst_id = item.dst;
                        ev.label.assign(item.label.data(), item.label.size());
                        ev.weight = item.weight;
                        if (!item.value.empty() && item.value != "{}") {
                            ev.payload.assign(item.value.data(), item.value.size());
                        }
                        cdc_bus_->publish(std::move(ev));
                        break;
                    case MutationOp::DelEdge:
                        ev.op = GraphCdcOp::EDGE_DEL;
                        ev.src_id = item.src;
                        ev.dst_id = item.dst;
                        ev.label.assign(item.label.data(), item.label.size());
                        ev.weight = item.weight;
                        cdc_bus_->publish(std::move(ev));
                        break;
                    case MutationOp::PutRaw:
                    case MutationOp::CasRaw:
                        ev.op = GraphCdcOp::KV_PUT;
                        ev.key.assign(item.key.data(), item.key.size());
                        ev.payload.assign(item.value.data(), item.value.size());
                        cdc_bus_->publish(std::move(ev));
                        break;
                    case MutationOp::DelRaw:
                        ev.op = GraphCdcOp::KV_DEL;
                        ev.key.assign(item.key.data(), item.key.size());
                        cdc_bus_->publish(std::move(ev));
                        break;
                }
            }
        }
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

dendron::Result<void> Engine::transform_blob_impl(
    std::string_view key,
    const dendron::CompiledLens& lens,
    lite3cpp::Buffer& out,
    uint32_t principal_id,
    lite3cpp::BufferView lens_ctx,
    std::optional<size_t> max_output_bytes) {
    auto fail = [&](dendron::ErrorCode code, std::string msg) -> dendron::Result<void> {
        out.clear();
        return dendron::Result<void>::failure(dendron::Diagnostic{
            dendron::Severity::Error,
            code,
            std::move(msg),
            dendron::kInvalidNode,
            {},
        });
    };

    if (!store_ || key.empty()) {
        return fail(dendron::ErrorCode::DomainValidationFailed,
                    "key is empty or store is unavailable");
    }
    const auto node_id = parse_node_key_id(key);
    const size_t stripe = key_rmw_stripe(key, node_id, node_rmw_locks_.size());
    std::lock_guard<std::mutex> lock(node_rmw_locks_[stripe]);

    auto blob = store_->get_blob(key, principal_id);
    if (!blob) {
        return fail(dendron::ErrorCode::DomainValidationFailed,
                    "key not found or access denied");
    }
    auto bv = blob->view();
    if (bv.size() < sizeof(lite3cpp::PackedNodeLayout)) {
        return fail(dendron::ErrorCode::WireDecodeError,
                    "stored blob is malformed or truncated");
    }

    lite3cpp::BufferView in_view(bv.data(), bv.size());
    auto res = lens.apply(in_view, out, lens_ctx);
    if (!res.ok()) {
        return fail(res.error != dendron::ErrorCode::Ok ? res.error
                                                        : dendron::ErrorCode::DomainValidationFailed,
                    "lens execution failed");
    }

    if (max_output_bytes.has_value() && out.size() > *max_output_bytes) {
        return fail(dendron::ErrorCode::DomainValidationFailed,
                    "lens output size (" + std::to_string(out.size()) +
                        ") exceeds max_output_bytes (" + std::to_string(*max_output_bytes) + ")");
    }

    if (has_active_prefixes_.load(std::memory_order_acquire)) [[unlikely]] {
        if (auto active_type = resolve_active_type(key)) {
            dendron::EvalFrame frame;
            auto vr = active_type->validate(out.view(), frame, lens_ctx);
            if (!vr.ok) {
                return fail(vr.error != dendron::ErrorCode::Ok
                                ? vr.error
                                : dendron::ErrorCode::DomainValidationFailed,
                            vr.check_name.empty() ? vr.detail : (vr.check_name + ": " + vr.detail));
            }
            lite3cpp::Buffer migrated_buf;
            lite3cpp::BufferView cur_in_view;
            auto mig_res = maybe_migrate_old_view(
                *active_type, active_types_, in_view, migrated_buf, frame, lens_ctx, cur_in_view);
            if (!mig_res.ok) {
                return fail(mig_res.error != dendron::ErrorCode::Ok
                                ? mig_res.error
                                : dendron::ErrorCode::DomainValidationFailed,
                            mig_res.check_name.empty()
                                ? mig_res.detail
                                : (mig_res.check_name + ": " + mig_res.detail));
            }
            auto gr = active_type->can_transition(cur_in_view, out.view(), frame, lens_ctx);
            if (!gr.ok) {
                return fail(gr.error != dendron::ErrorCode::Ok
                                ? gr.error
                                : dendron::ErrorCode::DomainValidationFailed,
                            gr.check_name.empty() ? gr.detail : (gr.check_name + ": " + gr.detail));
            }
        }
    }

    std::string key_str(key.data(), key.size());
    std::string out_str(reinterpret_cast<const char*>(out.data()), out.size());
    try {
        store_->put(key_str, std::move(out_str), principal_id);
    } catch (const std::exception& e) {
        return fail(dendron::ErrorCode::DomainValidationFailed, e.what());
    } catch (...) {
        return fail(dendron::ErrorCode::DomainValidationFailed,
                    "failed to persist transformed blob");
    }

    if (node_id.has_value()) {
        invalidate_node_cache(*node_id);
    }
    if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
        GraphCdcEvent ev;
        ev.hlc = hlc_.now();
        ev.key.assign(key.data(), key.size());
        ev.payload.assign(reinterpret_cast<const char*>(out.data()), out.size());
        if (node_id.has_value()) {
            ev.op = GraphCdcOp::NODE_PUT;
            ev.node_id = *node_id;
        } else {
            ev.op = GraphCdcOp::KV_PUT;
        }
        cdc_bus_->publish(std::move(ev));
    }
    return dendron::Result<void>::success();
}

bool Engine::transform_blob(std::string_view key,
                            const dendron::CompiledLens& lens,
                            lite3cpp::Buffer& out,
                            uint32_t principal_id,
                            lite3cpp::BufferView lens_ctx) {
    return transform_blob_impl(key, lens, out, principal_id, lens_ctx, std::nullopt).ok();
}

dendron::Result<lite3cpp::Buffer> Engine::transform_blob_bundle(
    std::string_view key,
    lite3cpp::BufferView bundle_view,
    const dendron::synth::IBundleSealer& sealer,
    uint32_t principal_id,
    lite3cpp::BufferView ctx_view,
    dendron::synth::UnpackOptions opts) {
    auto fail = [](dendron::ErrorCode code, std::string msg) {
        return dendron::Result<lite3cpp::Buffer>::failure(dendron::Diagnostic{
            dendron::Severity::Error,
            code,
            std::move(msg),
            dendron::kInvalidNode,
            {},
        });
    };

    try {
        // Production execution strictly requires APPROVED bundles; ignore any caller override.
        opts.allow_verified_only = false;

        auto schema = dendron::default_lens_schema();
        auto unpacked = dendron::synth::unpack_verified_bundle(
            bundle_view, kSynthProfileLens, schema->fingerprint(), sealer, opts);
        if (!unpacked.ok()) {
            return dendron::Result<lite3cpp::Buffer>::failure(unpacked.diagnostics());
        }

        const dendron::synth::VerifiedBundleView& view = unpacked.value();
        if (view.lifecycle.status != dendron::synth::BundleStatus::Approved) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Lens bundle must have APPROVED lifecycle status");
        }
        if (view.artifact_kind != dendron::synth::ArtifactKind::AstModule) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Lens bundle artifact_kind mismatch (expected ast_module, got " +
                            std::string(dendron::synth::artifact_kind_name(view.artifact_kind)) +
                            ")");
        }
        if (view.payload_bytes.empty()) {
            return fail(dendron::ErrorCode::WireDecodeError, "Lens bundle payload_lite3 is empty");
        }

        const lite3cpp::Buffer payload_buf =
            lite3cpp::Buffer::from_view(view.payload_bytes.data(), view.payload_bytes.size());
        auto compiled = dendron::CompiledLens::compile_lite3(
            payload_buf, schema, view.exec_limits.vm_limits);
        if (!compiled.ok()) {
            return dendron::Result<lite3cpp::Buffer>::failure(compiled.diagnostics());
        }

        const auto& lens = compiled.value();
        if (!lens || !lens->program()) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Compiled lens program is missing");
        }
        if (lens->program()->code.size() > view.exec_limits.max_bytecode_ops) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Compiled lens bytecode ops (" +
                            std::to_string(lens->program()->code.size()) +
                            ") exceed bundle max_bytecode_ops (" +
                            std::to_string(view.exec_limits.max_bytecode_ops) + ")");
        }

        lite3cpp::Buffer out;
        auto tr = transform_blob_impl(
            key, *lens, out, principal_id, ctx_view, view.exec_limits.max_output_bytes);
        if (!tr.ok()) {
            return dendron::Result<lite3cpp::Buffer>::failure(tr.diagnostics());
        }
        return dendron::Result<lite3cpp::Buffer>::success(std::move(out));
    } catch (const std::exception& e) {
        return fail(dendron::ErrorCode::WireDecodeError, e.what());
    } catch (...) {
        return fail(dendron::ErrorCode::WireDecodeError,
                    "Unknown exception in transform_blob_bundle");
    }
}

dendron::Result<std::shared_ptr<const dendron::ActiveType>> Engine::register_active_type_bundle(
    lite3cpp::BufferView bundle_view,
    const dendron::synth::IBundleSealer& sealer,
    dendron::synth::UnpackOptions opts) {
    using Ret = dendron::Result<std::shared_ptr<const dendron::ActiveType>>;
    auto fail = [](dendron::ErrorCode code, std::string msg) {
        return Ret::failure(dendron::Diagnostic{
            dendron::Severity::Error,
            code,
            std::move(msg),
            dendron::kInvalidNode,
            {},
        });
    };

    try {
        // Production registration strictly requires APPROVED bundles; ignore any caller override.
        opts.allow_verified_only = false;

        auto schema = dendron::default_active_schema();
        auto unpacked = dendron::synth::unpack_verified_bundle(
            bundle_view, kSynthProfileActiveType, schema->fingerprint(), sealer, opts);
        if (!unpacked.ok()) {
            return Ret::failure(unpacked.diagnostics());
        }

        const dendron::synth::VerifiedBundleView& view = unpacked.value();
        if (view.lifecycle.status != dendron::synth::BundleStatus::Approved) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "ActiveType bundle must have APPROVED lifecycle status");
        }
        if (view.artifact_kind != dendron::synth::ArtifactKind::ActiveTypeSpec) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "ActiveType bundle artifact_kind mismatch (expected active_type, got " +
                            std::string(dendron::synth::artifact_kind_name(view.artifact_kind)) +
                            ")");
        }
        if (view.payload_bytes.empty()) {
            return fail(dendron::ErrorCode::WireDecodeError,
                        "ActiveType bundle payload_lite3 is empty");
        }

        const lite3cpp::Buffer payload_buf =
            lite3cpp::Buffer::from_view(view.payload_bytes.data(), view.payload_bytes.size());
        auto compiled_res = dendron::ActiveType::compile_lite3(
            payload_buf, &active_types_, schema, view.exec_limits.vm_limits);
        if (!compiled_res.ok()) {
            return Ret::failure(compiled_res.diagnostics());
        }

        std::shared_ptr<const dendron::ActiveType> compiled = std::move(compiled_res.value());
        if (!compiled) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Compiled ActiveType is null");
        }
        if (compiled->max_program_bytecode_ops() > view.exec_limits.max_bytecode_ops) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Compiled ActiveType max program bytecode ops (" +
                            std::to_string(compiled->max_program_bytecode_ops()) +
                            ") exceed bundle max_bytecode_ops (" +
                            std::to_string(view.exec_limits.max_bytecode_ops) + ")");
        }

        // Preserve immutability & anti-hijack guarantees:
        // duplicate same-fingerprint returns existing; different-fingerprint fails DuplicateDefinition.
        std::lock_guard<std::mutex> reg_lock(active_type_reg_mu_);
        if (auto existing =
                active_types_.find_by_name_version(compiled->name(), compiled->version())) {
            if (existing->type_fingerprint() == compiled->type_fingerprint()) {
                return Ret::success(std::move(existing));
            }
            return fail(dendron::ErrorCode::DuplicateDefinition,
                        "ActiveType '" + compiled->qualified_name() +
                            "' is already registered with a different fingerprint");
        }

        if (!active_types_.register_type(compiled)) {
            return fail(dendron::ErrorCode::DomainValidationFailed,
                        "Failed to register ActiveType '" + compiled->qualified_name() + "'");
        }
        return Ret::success(std::move(compiled));
    } catch (const std::exception& e) {
        return fail(dendron::ErrorCode::WireDecodeError, e.what());
    } catch (...) {
        return fail(dendron::ErrorCode::WireDecodeError,
                    "Unknown exception in register_active_type_bundle");
    }
}

void Engine::bind_active_type_prefix(std::string prefix, std::shared_ptr<const dendron::ActiveType> type) {
    if (prefix.empty() || !type) {
        return;
    }
    active_types_.register_type(type);
    std::unique_lock<std::shared_mutex> lock(active_prefix_mu_);
    bool replaced = false;
    for (auto& [p, t] : active_prefixes_) {
        if (p == prefix) {
            t = std::move(type);
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        active_prefixes_.emplace_back(std::move(prefix), std::move(type));
        std::sort(active_prefixes_.begin(), active_prefixes_.end(),
                  [](const auto& a, const auto& b) {
                      if (a.first.size() != b.first.size()) {
                          return a.first.size() > b.first.size();
                      }
                      return a.first < b.first;
                  });
    }
    has_active_prefixes_.store(!active_prefixes_.empty(), std::memory_order_release);
}

bool Engine::unbind_active_type_prefix(std::string_view prefix) {
    if (prefix.empty()) {
        return false;
    }
    std::unique_lock<std::shared_mutex> lock(active_prefix_mu_);
    auto it = std::find_if(active_prefixes_.begin(), active_prefixes_.end(),
                           [&](const auto& entry) { return entry.first == prefix; });
    if (it == active_prefixes_.end()) {
        return false;
    }
    active_prefixes_.erase(it);
    has_active_prefixes_.store(!active_prefixes_.empty(), std::memory_order_release);
    return true;
}

std::shared_ptr<const dendron::ActiveType> Engine::resolve_active_type(
    std::string_view key,
    lite3cpp::BufferView payload) const {
    if (has_active_prefixes_.load(std::memory_order_acquire)) {
        std::shared_lock<std::shared_mutex> lock(active_prefix_mu_);
        for (const auto& [prefix, type] : active_prefixes_) {
            if (key.starts_with(prefix)) {
                return type;
            }
        }
    }

    if (!payload.empty()) {
        return active_types_.resolve_from_buffer(payload);
    }
    return nullptr;
}

dendron::ActiveValidationResult Engine::put_active(
    std::string_view key,
    lite3cpp::BufferView payload,
    std::shared_ptr<const dendron::ActiveType> explicit_type,
    uint32_t principal_id,
    lite3cpp::BufferView ctx) {
    if (!store_ || key.empty()) {
        return dendron::ActiveValidationResult{
            false,
            dendron::ErrorCode::DomainValidationFailed,
            {},
            "key is empty or store is unavailable",
        };
    }

    if (principal_id != INTERNAL_UID && principal_id != ADMIN_UID) {
        const auto perm = store_->credentials().check_permission(principal_id, key);
        if (!(perm & l3kv::Permission::WRITE) && !(perm & l3kv::Permission::ADMIN)) {
            return dendron::ActiveValidationResult{
                false,
                dendron::ErrorCode::DomainValidationFailed,
                {},
                "Unauthorized: Access Denied for key " + std::string(key),
            };
        }
    }

    const auto node_id = parse_node_key_id(key);
    const size_t stripe = key_rmw_stripe(key, node_id, node_rmw_locks_.size());
    std::lock_guard<std::mutex> lock(node_rmw_locks_[stripe]);

    auto bound_type = resolve_active_type(key);
    auto type = explicit_type ? explicit_type : resolve_active_type(key, payload);
    if (!type) {
        return dendron::ActiveValidationResult{
            false,
            dendron::ErrorCode::UnknownOp,
            {},
            "no ActiveType resolved for key",
        };
    }

    dendron::EvalFrame frame;
    auto vr = type->validate(payload, frame, ctx);
    if (!vr.ok) {
        return vr;
    }

    try {
        auto existing_blob = store_->get_blob(key, INTERNAL_UID);
        if (existing_blob) {
            auto bv = existing_blob->view();
            if (bv.size() < sizeof(lite3cpp::PackedNodeLayout)) {
                return dendron::ActiveValidationResult{
                    false,
                    dendron::ErrorCode::WireDecodeError,
                    {},
                    "Existing stored blob is malformed or truncated",
                };
            }
            lite3cpp::BufferView old_view(bv.data(), bv.size());
            if (!bound_type) {
                if (auto stored_type = active_types_.resolve_from_buffer(old_view)) {
                    const bool name_diff = (type->name() != stored_type->name());
                    const bool same_ver_fp_diff =
                        (type->version() == stored_type->version() &&
                         type->type_fingerprint() != stored_type->type_fingerprint());
                    if (name_diff || same_ver_fp_diff) {
                        return dendron::ActiveValidationResult{
                            false,
                            dendron::ErrorCode::TypeMismatch,
                            {},
                            "Cannot override existing ActiveType '" + stored_type->qualified_name() +
                                "' with '" + type->qualified_name() + "'",
                        };
                    }
                }
            }
            lite3cpp::Buffer migrated_buf;
            lite3cpp::BufferView cur_old_view;
            auto mig_res = maybe_migrate_old_view(
                *type, active_types_, old_view, migrated_buf, frame, ctx, cur_old_view);
            if (!mig_res.ok) {
                return mig_res;
            }
            auto gr = type->can_transition(cur_old_view, payload, frame, ctx);
            if (!gr.ok) {
                return gr;
            }
        }

        std::string key_str(key.data(), key.size());
        std::string payload_str(reinterpret_cast<const char*>(payload.data()), payload.size());
        store_->put(std::move(key_str), std::move(payload_str), principal_id);
    } catch (const std::exception& e) {
        return dendron::ActiveValidationResult{
            false,
            dendron::ErrorCode::DomainValidationFailed,
            {},
            e.what(),
        };
    }

    if (node_id.has_value()) {
        invalidate_node_cache(*node_id);
    }
    if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
        GraphCdcEvent ev;
        ev.hlc = hlc_.now();
        ev.key.assign(key.data(), key.size());
        ev.payload.assign(reinterpret_cast<const char*>(payload.data()), payload.size());
        if (node_id.has_value()) {
            ev.op = GraphCdcOp::NODE_PUT;
            ev.node_id = *node_id;
        } else {
            ev.op = GraphCdcOp::KV_PUT;
        }
        cdc_bus_->publish(std::move(ev));
    }
    return dendron::ActiveValidationResult{true, dendron::ErrorCode::Ok, {}, {}};
}

dendron::ActiveValidationResult Engine::invoke_active_method(
    std::string_view key,
    std::string_view method_name,
    lite3cpp::Buffer& out,
    std::shared_ptr<const dendron::ActiveType> explicit_type,
    uint32_t principal_id,
    lite3cpp::BufferView ctx) {
    if (!store_ || key.empty()) {
        out.clear();
        return dendron::ActiveValidationResult{
            false,
            dendron::ErrorCode::DomainValidationFailed,
            std::string(method_name),
            "key is empty or store is unavailable",
        };
    }

    if (principal_id != INTERNAL_UID && principal_id != ADMIN_UID) {
        const auto perm = store_->credentials().check_permission(principal_id, key);
        const bool can_read = (perm & l3kv::Permission::READ) || (perm & l3kv::Permission::ADMIN);
        const bool can_write = (perm & l3kv::Permission::WRITE) || (perm & l3kv::Permission::ADMIN);
        if (!can_read || !can_write) {
            out.clear();
            return dendron::ActiveValidationResult{
                false,
                dendron::ErrorCode::DomainValidationFailed,
                std::string(method_name),
                "Unauthorized: Access Denied for key " + std::string(key),
            };
        }
    }

    const auto node_id = parse_node_key_id(key);
    const size_t stripe = key_rmw_stripe(key, node_id, node_rmw_locks_.size());
    std::lock_guard<std::mutex> lock(node_rmw_locks_[stripe]);

    try {
        auto existing_blob = store_->get_blob(key, principal_id);
        if (!existing_blob || existing_blob->view().size() < sizeof(lite3cpp::PackedNodeLayout)) {
            out.clear();
            return dendron::ActiveValidationResult{
                false,
                dendron::ErrorCode::DomainValidationFailed,
                std::string(method_name),
                "key not found",
            };
        }

        auto bv = existing_blob->view();
        lite3cpp::BufferView raw_view(bv.data(), bv.size());
        auto bound_type = resolve_active_type(key);
        auto type = explicit_type ? explicit_type : resolve_active_type(key, raw_view);
        if (!type) {
            out.clear();
            return dendron::ActiveValidationResult{
                false,
                dendron::ErrorCode::UnknownOp,
                std::string(method_name),
                "no ActiveType resolved for key",
            };
        }
        if (!bound_type && explicit_type) {
            if (auto stored_type = active_types_.resolve_from_buffer(raw_view)) {
                const bool name_diff = (type->name() != stored_type->name());
                const bool same_ver_fp_diff =
                    (type->version() == stored_type->version() &&
                     type->type_fingerprint() != stored_type->type_fingerprint());
                if (name_diff || same_ver_fp_diff) {
                    out.clear();
                    return dendron::ActiveValidationResult{
                        false,
                        dendron::ErrorCode::TypeMismatch,
                        std::string(method_name),
                        "Cannot override existing ActiveType '" + stored_type->qualified_name() +
                            "' with '" + type->qualified_name() + "'",
                    };
                }
            }
        }

        dendron::EvalFrame frame;
        lite3cpp::Buffer migrated_buf;
        lite3cpp::BufferView cur_view;
        auto mig_res = maybe_migrate_old_view(
            *type, active_types_, raw_view, migrated_buf, frame, ctx, cur_view);
        if (!mig_res.ok) {
            out.clear();
            return mig_res;
        }

        auto mr = type->invoke_method(cur_view, method_name, out, frame, ctx);
        if (!mr.ok) {
            out.clear();
            return mr;
        }

        std::string key_str(key.data(), key.size());
        std::string out_str(reinterpret_cast<const char*>(out.data()), out.size());
        store_->put(std::move(key_str), std::move(out_str), principal_id);

        if (node_id.has_value()) {
            invalidate_node_cache(*node_id);
        }
        if (cdc_enabled_.load(std::memory_order_relaxed) && cdc_bus_) [[unlikely]] {
            GraphCdcEvent ev;
            ev.hlc = hlc_.now();
            ev.key.assign(key.data(), key.size());
            ev.payload.assign(reinterpret_cast<const char*>(out.data()), out.size());
            if (node_id.has_value()) {
                ev.op = GraphCdcOp::NODE_PUT;
                ev.node_id = *node_id;
            } else {
                ev.op = GraphCdcOp::KV_PUT;
            }
            cdc_bus_->publish(std::move(ev));
        }
        return mr;
    } catch (const std::exception& e) {
        out.clear();
        return dendron::ActiveValidationResult{
            false,
            dendron::ErrorCode::DomainValidationFailed,
            std::string(method_name),
            e.what(),
        };
    }
}

} // namespace l3kvg
