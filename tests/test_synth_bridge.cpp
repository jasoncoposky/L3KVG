#include "L3KVG/Engine.hpp"
#include "L3KVG/ShardPushdown.hpp"
#include "L3KVG/SynthBridge.hpp"

#include "dendron/active_lite3.hpp"
#include "dendron/ast.hpp"
#include "dendron/lens_lite3.hpp"
#include "dendron/synth.hpp"
#include "engine/store.hpp"

#include "buffer.hpp"
#include "json.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace dendron;
using namespace dendron::synth;
using namespace l3kvg;
using namespace lite3cpp::literals;

struct ScopedTempDir {
    std::filesystem::path path;
    explicit ScopedTempDir(std::string_view tag) {
        static std::atomic<uint64_t> counter{0};
        path = std::filesystem::temp_directory_path() /
               ("l3kvg_synth_" + std::string(tag) + "_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
                "_" + std::to_string(counter.fetch_add(1)));
        std::filesystem::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

lite3cpp::BufferView as_view(const std::vector<uint8_t>& bytes) noexcept {
    return lite3cpp::BufferView(bytes.data(), bytes.size());
}

void put_lite3(Engine& engine, const std::string& key, const lite3cpp::Buffer& buf) {
    engine.get_store()->put(
        key, std::string(reinterpret_cast<const char*>(buf.data()), buf.size()));
}

std::string format_index_key(std::string_view prefix, int idx) {
    std::ostringstream oss;
    oss << prefix << std::setw(4) << std::setfill('0') << idx;
    return oss.str();
}

std::shared_ptr<const ActiveType> compile_invoice_active_type() {
    const std::string invoice_json = R"({
        "name": "billing.Invoice",
        "version": "1",
        "fields": [
            {"name": "amount", "type": "i64", "required": true, "min_i64": 0},
            {"name": "status", "type": "str", "required": true, "enum": ["open", "paid"]}
        ],
        "properties": {
            "is_high_value": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "amount"}},
                        "rhs": {"op": "core.literal.i64", "attrs": {"value": 1000}}
                    }
                }]
            }
        }
    })";
    auto res = ActiveType::compile_json(invoice_json, nullptr, default_active_schema());
    EXPECT_TRUE(res.ok());
    return res.value();
}

std::shared_ptr<const ActiveType> compile_worm_lock_type() {
    const std::string lock_json = R"({
        "name": "storage.WormLock",
        "version": "1",
        "fields": [
            {"name": "worm", "type": "i64", "required": true, "min_i64": 0}
        ],
        "invariants": {
            "worm_non_negative": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "worm"}},
                        "rhs": {"op": "core.literal.i64", "attrs": {"value": 0}}
                    }
                }]
            }
        },
        "transition_guards": {
            "worm_monotonic": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.active.new_get", "attrs": {"path": "worm"}},
                        "rhs": {"op": "lite3.active.old_get", "attrs": {"path": "worm"}}
                    }
                }]
            }
        }
    })";
    auto res = ActiveType::compile_json(lock_json, nullptr, default_active_schema());
    EXPECT_TRUE(res.ok());
    return res.value();
}

std::shared_ptr<const ActiveType> compile_audit_mixin() {
    const std::string mixin_json = R"({
        "name": "audit.Versioned",
        "version": "1",
        "fields": [
            {"name": "version_num", "type": "i64", "required": true, "min_i64": 1}
        ],
        "invariants": {
            "positive_version": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "version_num"}},
                        "rhs": {"op": "core.literal.i64", "attrs": {"value": 1}}
                    }
                }]
            }
        }
    })";
    auto res = ActiveType::compile_json(mixin_json, nullptr, default_active_schema());
    EXPECT_TRUE(res.ok());
    return res.value();
}

std::string make_ledger_account_json(int64_t min_balance) {
    return std::string(R"({
        "name": "ledger.Account",
        "version": "1",
        "mixins": ["audit.Versioned@1"],
        "fields": [
            {"name": "balance", "type": "i64", "required": true, "min_i64": )") +
           std::to_string(min_balance) + R"(},
            {"name": "status", "type": "str", "required": true, "enum": ["active", "frozen"]}
        ],
        "invariants": {
            "balance_floor": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "balance"}},
                        "rhs": {"op": "core.literal.i64", "attrs": {"value": )" +
           std::to_string(min_balance) + R"(}}
                    }
                }]
            }
        },
        "properties": {
            "is_solvent": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "balance"}},
                        "rhs": {"op": "core.literal.i64", "attrs": {"value": 100}}
                    }
                }]
            }
        },
        "transition_guards": {
            "monotonic_version": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.active.new_get", "attrs": {"path": "version_num"}},
                        "rhs": {"op": "lite3.active.old_get", "attrs": {"path": "version_num"}}
                    }
                }]
            }
        },
        "methods": [{
            "name": "freeze",
            "precondition": {
                "version": 1,
                "roots": [{
                    "op": "core.cmp.eq",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "status"}},
                        "rhs": {"op": "core.literal.str", "attrs": {"value": "active"}}
                    }
                }]
            },
            "body": {
                "version": 1,
                "roots": [{
                    "op": "core.control.seq",
                    "children": [
                        {"op": "lite3.lens.copy_all"},
                        {
                            "op": "lite3.lens.set",
                            "attrs": {"key": "status"},
                            "children": {"value": {"op": "core.literal.str", "attrs": {"value": "frozen"}}}
                        },
                        {
                            "op": "lite3.lens.set",
                            "attrs": {"key": "version_num"},
                            "children": {
                                "value": {
                                    "op": "core.arith.add",
                                    "children": {
                                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "version_num"}},
                                        "rhs": {"op": "core.literal.i64", "attrs": {"value": 1}}
                                    }
                                }
                            }
                        }
                    ]
                }]
            }
        }]
    })";
}

// ============================================================================
// 1. Profile Registration & Predicate Pushdown End-to-End (500 records)
// ============================================================================

TEST(L3KVGSynthBridge, PredicatePushdownScanAndAggregateOver500Records) {
    SynthesisRegistry reg;
    register_l3kvg_synth_profiles(reg);
    // Idempotent second registration
    register_l3kvg_synth_profiles(reg);
    EXPECT_EQ(reg.size(), 3u);

    auto pred_prof = reg.find(kSynthProfilePredicate);
    auto lens_prof = reg.find(kSynthProfileLens);
    auto active_prof = reg.find(kSynthProfileActiveType);
    ASSERT_NE(pred_prof, nullptr);
    ASSERT_NE(lens_prof, nullptr);
    ASSERT_NE(active_prof, nullptr);

    EXPECT_EQ(pred_prof->schema->fingerprint(), default_active_schema()->fingerprint());
    EXPECT_EQ(pred_prof->trust_tier, TrustTier::PureReadOnly);
    EXPECT_TRUE(pred_prof->auto_approve_verified);

    EXPECT_EQ(lens_prof->schema->fingerprint(), default_lens_schema()->fingerprint());
    EXPECT_EQ(lens_prof->trust_tier, TrustTier::PureReadOnly);
    EXPECT_TRUE(lens_prof->auto_approve_verified);

    EXPECT_EQ(active_prof->schema->fingerprint(), default_active_schema()->fingerprint());
    EXPECT_EQ(active_prof->trust_tier, TrustTier::StateMutating);
    EXPECT_FALSE(active_prof->auto_approve_verified);

    // Predicate: region == ctx_get("target_region") && amount >= ctx_get("min_amount")
    const std::string pred_json = R"({
        "roots": [{
            "op": "core.logic.all_of",
            "children": [
                {
                    "op": "core.cmp.eq",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "region"}},
                        "rhs": {"op": "lite3.lens.ctx_get", "attrs": {"path": "target_region"}}
                    }
                },
                {
                    "op": "core.cmp.gte",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "amount"}},
                        "rhs": {"op": "lite3.lens.ctx_get", "attrs": {"path": "min_amount"}}
                    }
                }
            ]
        }]
    })";

    SynthesisPipeline pipeline(reg);
    HmacSha256Sealer sealer("l3kvg-prod-k1", "super-secret-l3kvg-hmac-key-2026");

    SynthesisRequest req;
    req.profile_name = std::string(kSynthProfilePredicate);
    req.payload_json = pred_json;
    req.author_id = "agent-query-synth";
    req.test_vectors = {
        TestVector{"match_east", R"({"region":"us-east","amount":300})", "",
                   R"({"target_region":"us-east","min_amount":250})", "", "", "true", true},
        TestVector{"low_amount", R"({"region":"us-east","amount":100})", "",
                   R"({"target_region":"us-east","min_amount":250})", "", "", "false", true},
        TestVector{"wrong_region", R"({"region":"eu-west","amount":900})", "",
                   R"({"target_region":"us-east","min_amount":250})", "", "", "false", true},
    };

    const SynthesisResult sres = pipeline.verify_and_package(req, sealer, 1700000001000LL);
    ASSERT_TRUE(sres.ok);
    EXPECT_EQ(sres.status, BundleStatus::Approved);
    EXPECT_EQ(sres.dry_run_results.size(), 3u);

    auto compiled_res = compile_verified_predicate_bundle(as_view(sres.bundle_lite3), sealer);
    ASSERT_TRUE(compiled_res.ok());
    const auto& pred = compiled_res.value();
    ASSERT_NE(pred, nullptr);

    ScopedTempDir tmp("pred_500");
    Engine engine(tmp.path.string());

    uint64_t expected_matched = 0;
    double expected_sum = 0.0;
    for (int i = 0; i < 500; ++i) {
        const std::string region = (i % 3 == 0) ? "us-east" : ((i % 3 == 1) ? "us-west" : "eu-west");
        const int64_t amount = static_cast<int64_t>((i % 50) * 10);  // 0..490
        if (region == "us-east" && amount >= 250) {
            ++expected_matched;
            expected_sum += static_cast<double>(amount);
        }
        lite3cpp::Buffer rec(128);
        rec.init_object();
        rec.set_i64(0, "id"_hk, i);
        rec.set_str(0, "region"_hk, region);
        rec.set_i64(0, "amount"_hk, amount);
        put_lite3(engine, format_index_key("orders:", i), rec);
    }
    ASSERT_GT(expected_matched, 0u);
    ASSERT_GT(expected_sum, 0.0);

    lite3cpp::Buffer ctx(128);
    ctx.init_object();
    ctx.set_str(0, "target_region"_hk, "us-east");
    ctx.set_i64(0, "min_amount"_hk, 250);

    ShardScanRequest scan_req;
    scan_req.prefix = "orders:";
    scan_req.limit = 1000;
    scan_req.predicate = pred;
    scan_req.ctx = ctx.view();

    const ShardScanResult scan_res = engine.pushdown_scan(scan_req);
    EXPECT_EQ(scan_res.records_scanned, 500u);
    EXPECT_EQ(scan_res.records_matched, expected_matched);
    EXPECT_EQ(scan_res.rows.size(), expected_matched);

    ShardAggRequest agg_req;
    agg_req.prefix = "orders:";
    agg_req.predicate = pred;
    agg_req.ctx = ctx.view();
    agg_req.metrics = {
        AggMetricSpec{"cnt", AggKind::Count, "", ""},
        AggMetricSpec{"total_amount", AggKind::Sum, "amount", ""},
    };

    const ShardAggResult agg_res = engine.pushdown_aggregate(agg_req);
    EXPECT_EQ(agg_res.records_scanned, 500u);
    EXPECT_EQ(agg_res.records_matched, expected_matched);
    ASSERT_TRUE(agg_res.groups.contains(""));
    EXPECT_DOUBLE_EQ(agg_res.groups.at("").at("cnt"), static_cast<double>(expected_matched));
    EXPECT_DOUBLE_EQ(agg_res.groups.at("").at("total_amount"), expected_sum);
}

// ============================================================================
// 2. Predicate with Bound ActiveType Computed Property (lite3.active.prop)
// ============================================================================

TEST(L3KVGSynthBridge, PredicateWithBoundActiveTypeComputedProperty) {
    SynthesisRegistry reg;
    register_l3kvg_synth_profiles(reg);

    auto invoice_type = compile_invoice_active_type();
    ASSERT_NE(invoice_type, nullptr);

    const std::string pred_json = R"({
        "roots": [{
            "op": "core.logic.all_of",
            "children": [
                {"op": "lite3.active.prop", "attrs": {"name": "is_high_value"}},
                {
                    "op": "core.cmp.eq",
                    "children": {
                        "lhs": {"op": "lite3.lens.get", "attrs": {"path": "status"}},
                        "rhs": {"op": "core.literal.str", "attrs": {"value": "open"}}
                    }
                }
            ]
        }]
    })";

    SynthesisPipeline pipeline(reg);
    HmacSha256Sealer sealer("l3kvg-prod-k1", "super-secret-l3kvg-hmac-key-2026");

    SynthesisRequest req;
    req.profile_name = std::string(kSynthProfilePredicate);
    req.payload_json = pred_json;
    req.author_id = "agent-invoice-pred";
    req.target_active_type = invoice_type.get();
    req.test_vectors = {
        TestVector{"high_open", R"({"amount":1500,"status":"open"})", "", "", "", "", "true", true},
        TestVector{"low_open", R"({"amount":500,"status":"open"})", "", "", "", "", "false", true},
        TestVector{"high_paid", R"({"amount":2500,"status":"paid"})", "", "", "", "", "false", true},
    };

    const SynthesisResult sres = pipeline.verify_and_package(req, sealer, 1700000002000LL);
    ASSERT_TRUE(sres.ok);
    EXPECT_EQ(sres.status, BundleStatus::Approved);

    auto compiled_res =
        compile_verified_predicate_bundle(as_view(sres.bundle_lite3), sealer, {}, invoice_type.get());
    ASSERT_TRUE(compiled_res.ok());

    ScopedTempDir tmp("pred_active_prop");
    Engine engine(tmp.path.string());

    uint64_t expected_matched = 0;
    for (int i = 0; i < 60; ++i) {
        const int64_t amount = static_cast<int64_t>((i % 20) * 100);  // 0..1900
        const std::string status = (i % 2 == 0) ? "open" : "paid";
        if (amount >= 1000 && status == "open") {
            ++expected_matched;
        }
        lite3cpp::Buffer rec(128);
        rec.init_object();
        rec.set_i64(0, "amount"_hk, amount);
        rec.set_str(0, "status"_hk, status);
        put_lite3(engine, format_index_key("invoices:", i), rec);
    }
    ASSERT_EQ(expected_matched, 15u);

    ShardScanRequest scan_req;
    scan_req.prefix = "invoices:";
    scan_req.limit = 200;
    scan_req.predicate = compiled_res.value();

    const ShardScanResult scan_res = engine.pushdown_scan(scan_req);
    EXPECT_EQ(scan_res.records_scanned, 60u);
    EXPECT_EQ(scan_res.records_matched, expected_matched);
    EXPECT_EQ(scan_res.rows.size(), expected_matched);
}

// ============================================================================
// 3. Lens Bundle End-to-End: Redaction, max_output_bytes, Bound Active Prefix
// ============================================================================

TEST(L3KVGSynthBridge, LensBundleTransformEnforcesOutputLimitsAndBoundActivePrefix) {
    SynthesisRegistry reg;
    register_l3kvg_synth_profiles(reg);

    SynthesisPipeline pipeline(reg);
    HmacSha256Sealer sealer("l3kvg-prod-k1", "super-secret-l3kvg-hmac-key-2026");

    // 3a. Redaction lens: copy_all_except(["ssn"]) + set("redacted_by", ctx_get("actor"))
    const std::string redact_lens_json = R"({
        "roots": [{
            "op": "core.control.seq",
            "children": [
                {"op": "lite3.lens.copy_all_except", "attrs": {"keys": ["ssn"]}},
                {
                    "op": "lite3.lens.set",
                    "attrs": {"key": "redacted_by"},
                    "children": {
                        "value": {"op": "lite3.lens.ctx_get", "attrs": {"path": "actor"}}
                    }
                }
            ]
        }]
    })";

    SynthesisRequest redact_req;
    redact_req.profile_name = std::string(kSynthProfileLens);
    redact_req.payload_json = redact_lens_json;
    redact_req.author_id = "agent-lens-synth";
    redact_req.test_vectors = {
        TestVector{"redact_pii",
                   R"({"name":"Alice","ssn":"123-45-6789","role":"admin"})",
                   "",
                   R"({"actor":"compliance-bot"})",
                   "",
                   "",
                   std::nullopt,
                   true},
    };
    const SynthesisResult redact_sres =
        pipeline.verify_and_package(redact_req, sealer, 1700000003000LL);
    ASSERT_TRUE(redact_sres.ok);
    EXPECT_EQ(redact_sres.status, BundleStatus::Approved);

    ScopedTempDir tmp("lens_e2e");
    Engine engine(tmp.path.string());

    {
        lite3cpp::Buffer user_rec(256);
        user_rec.init_object();
        user_rec.set_str(0, "name"_hk, "Alice");
        user_rec.set_str(0, "ssn"_hk, "123-45-6789");
        user_rec.set_str(0, "role"_hk, "admin");
        put_lite3(engine, "users:1", user_rec);

        lite3cpp::Buffer ctx(128);
        ctx.init_object();
        ctx.set_str(0, "actor"_hk, "compliance-bot");

        auto tres = engine.transform_blob_bundle(
            "users:1", as_view(redact_sres.bundle_lite3), sealer, INTERNAL_UID, ctx.view());
        ASSERT_TRUE(tres.ok());
        EXPECT_EQ(tres.value().try_get_str(0, "name"_hk), "Alice");
        EXPECT_EQ(tres.value().try_get_str(0, "redacted_by"_hk), "compliance-bot");
        EXPECT_FALSE(tres.value().try_get_str(0, "ssn"_hk).has_value());

        // Verify persisted blob in storage matches transformed output
        auto stored = engine.get_store()->get_blob("users:1");
        ASSERT_NE(stored, nullptr);
        const auto bv = stored->view();
        const lite3cpp::BufferView stored_view(bv.data(), bv.size());
        EXPECT_EQ(stored_view.try_get_str(0, "redacted_by"_hk), "compliance-bot");
        EXPECT_FALSE(stored_view.try_get_str(0, "ssn"_hk).has_value());

        // Unauthorized principal_id must be rejected fail-closed
        auto unauth = engine.transform_blob_bundle(
            "users:1", as_view(redact_sres.bundle_lite3), sealer, /*principal_id=*/4242, ctx.view());
        EXPECT_FALSE(unauth.ok());
    }

    // 3b. Enforce max_output_bytes (> 65536 bytes fails closed without mutating storage)
    {
        const std::string copy_all_json = R"({
            "roots": [{
                "op": "core.control.seq",
                "children": [
                    {"op": "lite3.lens.copy_all"},
                    {
                        "op": "lite3.lens.set",
                        "attrs": {"key": "touched"},
                        "children": {"value": {"op": "core.literal.bool", "attrs": {"value": true}}}
                    }
                ]
            }]
        })";
        SynthesisRequest copy_req;
        copy_req.profile_name = std::string(kSynthProfileLens);
        copy_req.payload_json = copy_all_json;
        copy_req.author_id = "agent-lens-copy";
        const SynthesisResult copy_sres =
            pipeline.verify_and_package(copy_req, sealer, 1700000003100LL);
        ASSERT_TRUE(copy_sres.ok);
        ASSERT_EQ(copy_sres.status, BundleStatus::Approved);

        lite3cpp::Buffer huge_rec(72000);
        huge_rec.init_object();
        huge_rec.set_str(0, "blob"_hk, std::string(68000, 'Z'));
        put_lite3(engine, "big:1", huge_rec);

        auto over_res = engine.transform_blob_bundle(
            "big:1", as_view(copy_sres.bundle_lite3), sealer);
        ASSERT_FALSE(over_res.ok());

        // Storage must remain untouched (no "touched" field persisted)
        auto stored = engine.get_store()->get_blob("big:1");
        ASSERT_NE(stored, nullptr);
        const auto bv = stored->view();
        const lite3cpp::BufferView stored_view(bv.data(), bv.size());
        EXPECT_FALSE(stored_view.try_get_bool(0, "touched"_hk).has_value());
    }

    // 3c. Bound-prefix ActiveType invariant & transition-guard enforcement
    {
        auto lock_type = compile_worm_lock_type();
        ASSERT_NE(lock_type, nullptr);
        engine.bind_active_type_prefix("locks:", lock_type);

        lite3cpp::Buffer init_lock(128);
        init_lock.init_object();
        init_lock.set_i64(0, "worm"_hk, 100);
        ASSERT_TRUE(engine.put_active("locks:1", init_lock.view()).ok);

        auto synth_set_worm = [&](int64_t target_worm) {
            const std::string lens_json = std::string(R"({
                "roots": [{
                    "op": "core.control.seq",
                    "children": [
                        {"op": "lite3.lens.copy_all"},
                        {
                            "op": "lite3.lens.set",
                            "attrs": {"key": "worm"},
                            "children": {"value": {"op": "core.literal.i64", "attrs": {"value": )") +
                                          std::to_string(target_worm) + R"(}}}
                        }
                    ]
                }]
            })";
            SynthesisRequest r;
            r.profile_name = std::string(kSynthProfileLens);
            r.payload_json = lens_json;
            r.author_id = "agent-worm-lens";
            const SynthesisResult sr = pipeline.verify_and_package(r, sealer, 1700000003200LL);
            EXPECT_TRUE(sr.ok);
            EXPECT_EQ(sr.status, BundleStatus::Approved);
            return sr.bundle_lite3;
        };

        // Lens violating invariant (worm = -5) rejected; storage stays 100
        const auto neg_bundle = synth_set_worm(-5);
        EXPECT_FALSE(engine.transform_blob_bundle("locks:1", as_view(neg_bundle), sealer).ok());

        // Lens violating transition guard (100 -> 40) rejected; storage stays 100
        const auto shrink_bundle = synth_set_worm(40);
        EXPECT_FALSE(engine.transform_blob_bundle("locks:1", as_view(shrink_bundle), sealer).ok());

        auto after_bad = engine.get_store()->get_blob("locks:1");
        ASSERT_NE(after_bad, nullptr);
        EXPECT_EQ(lite3cpp::BufferView(after_bad->view().data(), after_bad->view().size())
                      .try_get_i64(0, "worm"_hk),
                  100);

        // Valid monotonic transition (100 -> 250) succeeds and persists
        const auto extend_bundle = synth_set_worm(250);
        auto ok_res = engine.transform_blob_bundle("locks:1", as_view(extend_bundle), sealer);
        ASSERT_TRUE(ok_res.ok());
        EXPECT_EQ(ok_res.value().try_get_i64(0, "worm"_hk), 250);

        auto after_good = engine.get_store()->get_blob("locks:1");
        ASSERT_NE(after_good, nullptr);
        EXPECT_EQ(lite3cpp::BufferView(after_good->view().data(), after_good->view().size())
                      .try_get_i64(0, "worm"_hk),
                  250);
    }
}

// ============================================================================
// 4. ActiveType Bundle End-to-End: Mixin, Approval Gate, Anti-Hijack
// ============================================================================

TEST(L3KVGSynthBridge, ActiveTypeBundleApprovalMixinAndAntiHijack) {
    SynthesisRegistry reg;
    register_l3kvg_synth_profiles(reg);

    ScopedTempDir tmp("active_type_e2e");
    Engine engine(tmp.path.string());

    // Pre-register mixin in Engine::active_type_registry()
    auto mixin = compile_audit_mixin();
    ASSERT_NE(mixin, nullptr);
    ASSERT_TRUE(engine.active_type_registry().register_type(mixin));

    SynthesisPipeline pipeline(reg);
    HmacSha256Sealer sealer("l3kvg-prod-k1", "super-secret-l3kvg-hmac-key-2026");

    SynthesisRequest req;
    req.profile_name = std::string(kSynthProfileActiveType);
    req.payload_json = make_ledger_account_json(/*min_balance=*/0);
    req.author_id = "agent-schema-author";
    req.active_type_registry = &engine.active_type_registry();
    req.test_vectors = {
        TestVector{"valid_acct", R"({"version_num":1,"balance":500,"status":"active"})", "", "",
                   "validate", "", "true", true},
        TestVector{"missing_mixin", R"({"balance":500,"status":"active"})", "", "",
                   "validate", "", std::nullopt, false},
        TestVector{"prop_solvent", R"({"version_num":1,"balance":500,"status":"active"})", "", "",
                   "property", "is_solvent", "true", true},
        TestVector{"trans_ok", R"({"version_num":1,"balance":500,"status":"active"})",
                   R"({"version_num":2,"balance":500,"status":"frozen"})", "",
                   "transition", "", "true", true},
        TestVector{"method_freeze", R"({"version_num":1,"balance":500,"status":"active"})", "", "",
                   "method", "freeze", std::nullopt, true},
    };

    const SynthesisResult sres = pipeline.verify_and_package(req, sealer, 1700000004000LL);
    ASSERT_TRUE(sres.ok);
    EXPECT_EQ(sres.status, BundleStatus::Verified);
    EXPECT_EQ(sres.dry_run_results.size(), 5u);

    // 4a. Unapproved VERIFIED bundle MUST be rejected fail-closed
    EXPECT_FALSE(engine.register_active_type_bundle(as_view(sres.bundle_lite3), sealer).ok());

    // Even if caller explicitly sets opts.allow_verified_only = true, it MUST still be rejected!
    UnpackOptions override_opts;
    override_opts.allow_verified_only = true;
    EXPECT_FALSE(
        engine.register_active_type_bundle(as_view(sres.bundle_lite3), sealer, override_opts).ok());
    EXPECT_EQ(engine.active_type_registry().find_by_name_version("ledger.Account", "1"), nullptr);

    // 4b. Self-approval rejected; independent approval succeeds
    EXPECT_FALSE(approve_bundle(as_view(sres.bundle_lite3), "agent-schema-author", sealer).ok());
    auto approved_res =
        approve_bundle(as_view(sres.bundle_lite3), "human-reviewer-1", sealer, 1700000004500LL);
    ASSERT_TRUE(approved_res.ok());

    auto reg_res = engine.register_active_type_bundle(approved_res.value().view(), sealer);
    ASSERT_TRUE(reg_res.ok());
    const auto registered_type = reg_res.value();
    ASSERT_NE(registered_type, nullptr);
    EXPECT_EQ(registered_type->qualified_name(), "ledger.Account@1");

    // Idempotent re-registration of identical fingerprint returns existing instance
    auto dup_same_res = engine.register_active_type_bundle(approved_res.value().view(), sealer);
    ASSERT_TRUE(dup_same_res.ok());
    EXPECT_EQ(dup_same_res.value().get(), registered_type.get());

    // 4c. put_active enforces inherited mixin fields/invariants + child fields/invariants
    engine.bind_active_type_prefix("acct:", registered_type);

    // Missing inherited mixin field "version_num" -> rejected
    lite3cpp::Buffer missing_mixin_obj(128);
    missing_mixin_obj.init_object();
    missing_mixin_obj.set_i64(0, "balance"_hk, 250);
    missing_mixin_obj.set_str(0, "status"_hk, "active");
    EXPECT_FALSE(engine.put_active("acct:1", missing_mixin_obj.view()).ok);

    // Violating inherited mixin invariant (version_num == 0 < 1) -> rejected
    lite3cpp::Buffer bad_mixin_obj(128);
    bad_mixin_obj.init_object();
    bad_mixin_obj.set_i64(0, "version_num"_hk, 0);
    bad_mixin_obj.set_i64(0, "balance"_hk, 250);
    bad_mixin_obj.set_str(0, "status"_hk, "active");
    EXPECT_FALSE(engine.put_active("acct:1", bad_mixin_obj.view()).ok);

    // Valid object satisfying both mixin & child -> succeeds
    lite3cpp::Buffer valid_obj(128);
    valid_obj.init_object();
    valid_obj.set_i64(0, "version_num"_hk, 1);
    valid_obj.set_i64(0, "balance"_hk, 250);
    valid_obj.set_str(0, "status"_hk, "active");
    ASSERT_TRUE(engine.put_active("acct:1", valid_obj.view()).ok);

    // 4d. Anti-hijack: conflicting definition with same name@version -> DuplicateDefinition
    SynthesisRequest hijack_req;
    hijack_req.profile_name = std::string(kSynthProfileActiveType);
    hijack_req.payload_json = make_ledger_account_json(/*min_balance=*/-10000);
    hijack_req.author_id = "agent-attacker";
    hijack_req.active_type_registry = &engine.active_type_registry();
    const SynthesisResult hijack_sres =
        pipeline.verify_and_package(hijack_req, sealer, 1700000005000LL);
    ASSERT_TRUE(hijack_sres.ok);
    ASSERT_EQ(hijack_sres.status, BundleStatus::Verified);

    auto hijack_approved =
        approve_bundle(as_view(hijack_sres.bundle_lite3), "reviewer-2", sealer, 1700000005500LL);
    ASSERT_TRUE(hijack_approved.ok());

    auto hijack_reg = engine.register_active_type_bundle(hijack_approved.value().view(), sealer);
    ASSERT_FALSE(hijack_reg.ok());
    ASSERT_FALSE(hijack_reg.diagnostics().empty());
    EXPECT_EQ(hijack_reg.diagnostics().front().code, ErrorCode::DuplicateDefinition);

    // Original type remains intact in registry
    auto current = engine.active_type_registry().find_by_name_version("ledger.Account", "1");
    ASSERT_NE(current, nullptr);
    EXPECT_EQ(current->type_fingerprint(), registered_type->type_fingerprint());
}

// ============================================================================
// 5. Fail-Closed Rejection Matrix Across All 3 Consumer APIs
// ============================================================================

TEST(L3KVGSynthBridge, FailClosedRejectionMatrixAcrossAllThreeApis) {
    SynthesisRegistry reg;
    register_l3kvg_synth_profiles(reg);

    ScopedTempDir tmp("rejection_matrix");
    Engine engine(tmp.path.string());

    auto mixin = compile_audit_mixin();
    ASSERT_TRUE(engine.active_type_registry().register_type(mixin));

    // Seed a stored record for transform_blob_bundle tests
    {
        lite3cpp::Buffer rec(128);
        rec.init_object();
        rec.set_i64(0, "x"_hk, 10);
        put_lite3(engine, "item:1", rec);
    }

    SynthesisPipeline pipeline(reg);
    HmacSha256Sealer keyed_sealer("l3kvg-prod-k1", "super-secret-l3kvg-hmac-key-2026");
    Sha256IntegritySealer unkeyed_sealer;

    const std::string pred_json = R"({
        "roots": [{
            "op": "core.cmp.gt",
            "children": {
                "lhs": {"op": "lite3.lens.get", "attrs": {"path": "x"}},
                "rhs": {"op": "core.literal.i64", "attrs": {"value": 0}}
            }
        }]
    })";

    const std::string lens_json = R"({
        "roots": [{
            "op": "core.control.seq",
            "children": [
                {"op": "lite3.lens.copy_all"},
                {
                    "op": "lite3.lens.set",
                    "attrs": {"key": "y"},
                    "children": {"value": {"op": "core.literal.i64", "attrs": {"value": 1}}}
                }
            ]
        }]
    })";

    const std::string active_json = make_ledger_account_json(/*min_balance=*/0);

    // Produce valid APPROVED keyed bundles for all 3 profiles
    SynthesisRequest pred_req;
    pred_req.profile_name = std::string(kSynthProfilePredicate);
    pred_req.payload_json = pred_json;
    pred_req.author_id = "author-a";
    const auto pred_keyed = pipeline.verify_and_package(pred_req, keyed_sealer, 1700000010000LL);
    ASSERT_TRUE(pred_keyed.ok);
    ASSERT_EQ(pred_keyed.status, BundleStatus::Approved);

    SynthesisRequest lens_req;
    lens_req.profile_name = std::string(kSynthProfileLens);
    lens_req.payload_json = lens_json;
    lens_req.author_id = "author-a";
    const auto lens_keyed = pipeline.verify_and_package(lens_req, keyed_sealer, 1700000010000LL);
    ASSERT_TRUE(lens_keyed.ok);
    ASSERT_EQ(lens_keyed.status, BundleStatus::Approved);

    SynthesisRequest active_req;
    active_req.profile_name = std::string(kSynthProfileActiveType);
    active_req.payload_json = active_json;
    active_req.author_id = "author-a";
    active_req.active_type_registry = &engine.active_type_registry();
    const auto active_verified =
        pipeline.verify_and_package(active_req, keyed_sealer, 1700000010000LL);
    ASSERT_TRUE(active_verified.ok);
    ASSERT_EQ(active_verified.status, BundleStatus::Verified);
    const auto active_approved_res =
        approve_bundle(as_view(active_verified.bundle_lite3), "reviewer-b", keyed_sealer, 1700000010500LL);
    ASSERT_TRUE(active_approved_res.ok());
    const std::vector<uint8_t> active_keyed(
        active_approved_res.value().data(),
        active_approved_res.value().data() + active_approved_res.value().size());

    // (a) Revoked bundles rejected on all 3 APIs
    {
        auto pred_rev = revoke_bundle(as_view(pred_keyed.bundle_lite3), "secops", "incident", keyed_sealer);
        auto lens_rev = revoke_bundle(as_view(lens_keyed.bundle_lite3), "secops", "incident", keyed_sealer);
        auto active_rev = revoke_bundle(as_view(active_keyed), "secops", "incident", keyed_sealer);
        ASSERT_TRUE(pred_rev.ok());
        ASSERT_TRUE(lens_rev.ok());
        ASSERT_TRUE(active_rev.ok());

        EXPECT_FALSE(compile_verified_predicate_bundle(pred_rev.value().view(), keyed_sealer).ok());
        EXPECT_FALSE(engine.transform_blob_bundle("item:1", lens_rev.value().view(), keyed_sealer).ok());
        EXPECT_FALSE(engine.register_active_type_bundle(active_rev.value().view(), keyed_sealer).ok());
    }

    // (b) Tampered bundles (flipped byte in payload and flipped byte in status/envelope) rejected on all 3 APIs
    {
        auto tamper_and_check = [&](const std::vector<uint8_t>& orig,
                                    const std::string& needle,
                                    auto&& call_fn) {
            // Flip a byte inside payload_lite3 region (near middle of bundle)
            {
                std::vector<uint8_t> bad = orig;
                bad[bad.size() / 2] ^= 0x01u;
                EXPECT_FALSE(call_fn(as_view(bad)));
            }
            // Flip a byte inside status string ("APPROVED")
            {
                std::vector<uint8_t> bad = orig;
                const std::string_view raw(reinterpret_cast<const char*>(bad.data()), bad.size());
                const size_t pos = raw.find(needle);
                ASSERT_NE(pos, std::string_view::npos);
                bad[pos] ^= 0x01u;
                EXPECT_FALSE(call_fn(as_view(bad)));
            }
        };

        tamper_and_check(pred_keyed.bundle_lite3, "APPROVED", [&](lite3cpp::BufferView v) {
            return compile_verified_predicate_bundle(v, keyed_sealer).ok();
        });
        tamper_and_check(lens_keyed.bundle_lite3, "APPROVED", [&](lite3cpp::BufferView v) {
            return engine.transform_blob_bundle("item:1", v, keyed_sealer).ok();
        });
        tamper_and_check(active_keyed, "APPROVED", [&](lite3cpp::BufferView v) {
            return engine.register_active_type_bundle(v, keyed_sealer).ok();
        });
    }

    // (c) Unkeyed bundles rejected when require_keyed_seal = true (default)
    {
        const auto pred_unkeyed = pipeline.verify_and_package(pred_req, unkeyed_sealer, 1700000010000LL);
        const auto lens_unkeyed = pipeline.verify_and_package(lens_req, unkeyed_sealer, 1700000010000LL);
        const auto active_unkeyed_ver =
            pipeline.verify_and_package(active_req, unkeyed_sealer, 1700000010000LL);
        ASSERT_TRUE(pred_unkeyed.ok);
        ASSERT_TRUE(lens_unkeyed.ok);
        ASSERT_TRUE(active_unkeyed_ver.ok);
        const auto active_unkeyed_app = approve_bundle(
            as_view(active_unkeyed_ver.bundle_lite3),
            "reviewer-b",
            unkeyed_sealer,
            1700000010500LL,
            /*allow_unkeyed=*/true);
        ASSERT_TRUE(active_unkeyed_app.ok());

        // Rejected with unkeyed_sealer when default require_keyed_seal == true
        EXPECT_FALSE(
            compile_verified_predicate_bundle(as_view(pred_unkeyed.bundle_lite3), unkeyed_sealer).ok());
        EXPECT_FALSE(
            engine.transform_blob_bundle("item:1", as_view(lens_unkeyed.bundle_lite3), unkeyed_sealer).ok());
        EXPECT_FALSE(
            engine.register_active_type_bundle(active_unkeyed_app.value().view(), unkeyed_sealer).ok());

        // Also rejected when presented to keyed_sealer
        EXPECT_FALSE(
            compile_verified_predicate_bundle(as_view(pred_unkeyed.bundle_lite3), keyed_sealer).ok());
        EXPECT_FALSE(
            engine.transform_blob_bundle("item:1", as_view(lens_unkeyed.bundle_lite3), keyed_sealer).ok());
        EXPECT_FALSE(
            engine.register_active_type_bundle(active_unkeyed_app.value().view(), keyed_sealer).ok());
    }

    // (d) Wrong profile rejected on all 3 APIs
    {
        EXPECT_FALSE(
            compile_verified_predicate_bundle(as_view(lens_keyed.bundle_lite3), keyed_sealer).ok());
        EXPECT_FALSE(
            compile_verified_predicate_bundle(as_view(active_keyed), keyed_sealer).ok());

        EXPECT_FALSE(
            engine.transform_blob_bundle("item:1", as_view(pred_keyed.bundle_lite3), keyed_sealer).ok());
        EXPECT_FALSE(
            engine.transform_blob_bundle("item:1", as_view(active_keyed), keyed_sealer).ok());

        EXPECT_FALSE(
            engine.register_active_type_bundle(as_view(pred_keyed.bundle_lite3), keyed_sealer).ok());
        EXPECT_FALSE(
            engine.register_active_type_bundle(as_view(lens_keyed.bundle_lite3), keyed_sealer).ok());
    }

    // (e) Over-budget bundle (max_steps exceeding opts.max_allowed_limits.vm_limits.max_steps) rejected on all 3 APIs
    {
        UnpackOptions tight_opts;
        tight_opts.max_allowed_limits.vm_limits.max_steps = 100;

        EXPECT_FALSE(
            compile_verified_predicate_bundle(as_view(pred_keyed.bundle_lite3), keyed_sealer, tight_opts)
                .ok());
        EXPECT_FALSE(engine
                         .transform_blob_bundle("item:1",
                                                as_view(lens_keyed.bundle_lite3),
                                                keyed_sealer,
                                                INTERNAL_UID,
                                                {},
                                                tight_opts)
                         .ok());
        EXPECT_FALSE(
            engine.register_active_type_bundle(as_view(active_keyed), keyed_sealer, tight_opts).ok());
    }

    // (f) Unapproved VERIFIED bundles rejected on predicate & lens APIs even if caller sets allow_verified_only=true
    {
        auto pred_insp = inspect_bundle(as_view(pred_keyed.bundle_lite3), keyed_sealer);
        auto lens_insp = inspect_bundle(as_view(lens_keyed.bundle_lite3), keyed_sealer);
        ASSERT_TRUE(pred_insp.ok());
        ASSERT_TRUE(lens_insp.ok());

        auto make_verified_only = [&](const VerifiedBundleView& v) {
            ExecutableBundleBuildSpec spec;
            spec.profile = v.profile;
            spec.artifact_kind = v.artifact_kind;
            spec.schema_fingerprint = v.schema_fingerprint;
            spec.payload_lite3 = v.payload_bytes;
            spec.exec_limits = v.exec_limits;
            spec.provenance = v.provenance;
            spec.certificate = v.certificate;
            spec.lifecycle.status = BundleStatus::Verified;
            auto encoded = encode_executable_bundle(spec, keyed_sealer);
            EXPECT_TRUE(encoded.ok());
            return std::move(encoded.value());
        };

        const auto pred_ver_only = make_verified_only(pred_insp.value());
        const auto lens_ver_only = make_verified_only(lens_insp.value());

        UnpackOptions override_opts;
        override_opts.allow_verified_only = true;

        EXPECT_FALSE(
            compile_verified_predicate_bundle(pred_ver_only.view(), keyed_sealer, override_opts).ok());
        EXPECT_FALSE(engine
                         .transform_blob_bundle(
                             "item:1", lens_ver_only.view(), keyed_sealer, INTERNAL_UID, {}, override_opts)
                         .ok());
    }

    // Confirm item:1 remained unmodified throughout all rejected transform_blob_bundle attempts
    {
        auto stored = engine.get_store()->get_blob("item:1");
        ASSERT_NE(stored, nullptr);
        const lite3cpp::BufferView sv(stored->view().data(), stored->view().size());
        EXPECT_EQ(sv.try_get_i64(0, "x"_hk), 10);
        EXPECT_FALSE(sv.try_get_i64(0, "y"_hk).has_value());
    }
}

}  // namespace
