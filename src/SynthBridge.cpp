#include "L3KVG/SynthBridge.hpp"

#include "dendron/bytecode.hpp"

#include "exception.hpp"
#include "json.hpp"
#include "node.hpp"

#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace l3kvg {

namespace {

using namespace dendron;
using namespace dendron::synth;
using lite3cpp::Buffer;
using lite3cpp::BufferView;
using lite3cpp::Type;

Diagnostic make_error(ErrorCode code, std::string message) {
    Diagnostic d;
    d.severity = Severity::Error;
    d.code = code;
    d.message = std::move(message);
    d.node_id = kInvalidNode;
    return d;
}

std::string_view error_code_str(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:                        return "Ok";
        case ErrorCode::UnknownOp:                 return "UnknownOp";
        case ErrorCode::InvalidNodeId:             return "InvalidNodeId";
        case ErrorCode::CycleDetected:             return "CycleDetected";
        case ErrorCode::DepthLimitExceeded:        return "DepthLimitExceeded";
        case ErrorCode::NodeLimitExceeded:         return "NodeLimitExceeded";
        case ErrorCode::ArityMismatch:             return "ArityMismatch";
        case ErrorCode::CategoryMismatch:          return "CategoryMismatch";
        case ErrorCode::MissingRequiredAttr:       return "MissingRequiredAttr";
        case ErrorCode::UnknownAttr:               return "UnknownAttr";
        case ErrorCode::AttrTypeMismatch:          return "AttrTypeMismatch";
        case ErrorCode::EnumConstraintViolation:   return "EnumConstraintViolation";
        case ErrorCode::TypeMismatch:              return "TypeMismatch";
        case ErrorCode::UnboundVariable:           return "UnboundVariable";
        case ErrorCode::DomainValidationFailed:    return "DomainValidationFailed";
        case ErrorCode::SchemaFingerprintMismatch: return "SchemaFingerprintMismatch";
        case ErrorCode::WireDecodeError:           return "WireDecodeError";
        case ErrorCode::ExecStepLimitExceeded:     return "ExecStepLimitExceeded";
        case ErrorCode::ExecLoopLimitExceeded:     return "ExecLoopLimitExceeded";
        case ErrorCode::MissingHandler:            return "MissingHandler";
        case ErrorCode::DuplicateDefinition:       return "DuplicateDefinition";
    }
    return "UnknownError";
}

bool is_valid_object_view(BufferView view) noexcept {
    if (view.empty() || view.size() < lite3cpp::config::node_size) {
        return false;
    }
    const auto* root_packed =
        reinterpret_cast<const lite3cpp::PackedNodeLayout*>(view.data());
    return lite3cpp::NodeView(root_packed).type() == Type::Object;
}

bool parse_json_object(std::string_view json,
                       bool empty_as_empty_obj,
                       Buffer& out,
                       std::string& err_out) {
    try {
        if (json.empty()) {
            if (empty_as_empty_obj) {
                out.clear();
                out.init_object();
                return true;
            }
            out.clear();
            return true;
        }
        lite3cpp::lite3_json::from_json_into(json, out);
        if (!is_valid_object_view(out.view())) {
            err_out = "Expected JSON object input";
            return false;
        }
        return true;
    } catch (const lite3cpp::exception& e) {
        err_out = std::string("JSON parse error: ") + e.what();
        return false;
    } catch (const std::exception& e) {
        err_out = std::string("JSON parse error: ") + e.what();
        return false;
    } catch (...) {
        err_out = "Unknown JSON parse error";
        return false;
    }
}

uint64_t elapsed_ns_since(std::chrono::steady_clock::time_point start) noexcept {
    const auto delta = std::chrono::steady_clock::now() - start;
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(delta).count();
    return ns > 0 ? static_cast<uint64_t>(ns) : 0ULL;
}

void append_json_string(std::string& out, std::string_view sv) {
    out.push_back('"');
    for (unsigned char c : sv) {
        switch (c) {
            case '"':  out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (c < 0x20u) {
                    char esc[7];
                    std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned>(c));
                    out.append(esc, 6);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void append_json_value(std::string& out, const Value& v) {
    switch (v.type_id()) {
        case kTypeVoid:
            out.append("null");
            break;
        case kTypeBool:
            out.append(v.as_bool() ? "true" : "false");
            break;
        case kTypeInt64: {
            char buf[32];
            const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v.as_i64());
            if (ec == std::errc{}) {
                out.append(buf, static_cast<size_t>(ptr - buf));
            }
            break;
        }
        case kTypeFloat64: {
            double dv = v.as_f64();
            if (!std::isfinite(dv)) {
                out.append("null");
                break;
            }
            if (dv == 0.0) {
                dv = 0.0;  // normalize -0.0
            }
            char buf[64];
            const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), dv);
            if (ec != std::errc{}) {
                out.append("0.0");
                break;
            }
            const std::string_view sv(buf, static_cast<size_t>(ptr - buf));
            out.append(sv);
            if (sv.find_first_of(".eE") == std::string_view::npos) {
                out.append(".0");
            }
            break;
        }
        case kTypeString:
            append_json_string(out, v.as_string_view());
            break;
        case kTypeBytes: {
            const BytesView bv = v.as_bytes_view();
            append_json_string(out, base64_encode(std::span<const uint8_t>(bv.data, bv.size)));
            break;
        }
        case kTypeList: {
            out.push_back('[');
            if (const auto& list = v.as_list()) {
                for (size_t i = 0; i < list->size(); ++i) {
                    if (i > 0) out.push_back(',');
                    append_json_value(out, (*list)[i]);
                }
            }
            out.push_back(']');
            break;
        }
        case kTypeMap: {
            out.push_back('{');
            if (const auto& map = v.as_map()) {
                for (size_t i = 0; i < map->size(); ++i) {
                    if (i > 0) out.push_back(',');
                    append_json_string(out, (*map)[i].first);
                    out.push_back(':');
                    append_json_value(out, (*map)[i].second);
                }
            }
            out.push_back('}');
            break;
        }
        default:
            out.append("null");
            break;
    }
}

std::string dendron_value_to_json(const Value& v) {
    std::string out;
    out.reserve(64);
    append_json_value(out, v);
    return out;
}

// ============================================================================
// 1. l3kvg.predicate.v1 Evaluator
// ============================================================================

DryRunResult eval_predicate_dry_run(const SynthesisProfile&,
                                    const CompiledArtifact& compiled,
                                    const TestVector& vec,
                                    const BundleExecLimits& limits,
                                    const ActiveType*) {
    DryRunResult dr;
    dr.name = vec.name;

    if (!compiled.program) {
        dr.error = "Compiled predicate bytecode program is missing";
        return dr;
    }

    Buffer in_buf;
    Buffer ctx_buf;
    if (!parse_json_object(vec.input_json, /*empty_as_empty_obj=*/true, in_buf, dr.error)) {
        return dr;
    }
    if (!vec.ctx_json.empty() &&
        !parse_json_object(vec.ctx_json, /*empty_as_empty_obj=*/false, ctx_buf, dr.error)) {
        return dr;
    }

    EvalFrame frame;
    LensContext lctx{in_buf.view(), nullptr, ctx_buf.view()};
    ActiveContext actx{in_buf.view(), in_buf.view()};
    HostContext host;
    host.set(kLensContextHostSlot, &lctx);
    host.set(kActiveContextHostSlot, &actx);

    const auto start = std::chrono::steady_clock::now();
    const ExecResult er = BytecodeVM::run(*compiled.program, frame, host, limits.vm_limits);
    dr.elapsed_ns = elapsed_ns_since(start);
    dr.steps_used = er.steps_executed;

    if (!er.ok()) {
        dr.ok = false;
        dr.error = std::string(error_code_str(er.error));
        return dr;
    }
    if (er.value.type_id() != kTypeBool) {
        dr.ok = false;
        dr.error = "Predicate expression did not return a boolean value";
        return dr;
    }

    dr.ok = true;
    dr.actual_json = er.value.as_bool() ? "true" : "false";
    return dr;
}

// ============================================================================
// 2. l3kvg.lens.v1 Evaluator
// ============================================================================

DryRunResult eval_lens_dry_run(const SynthesisProfile&,
                               const CompiledArtifact& compiled,
                               const TestVector& vec,
                               const BundleExecLimits& limits,
                               const ActiveType*) {
    DryRunResult dr;
    dr.name = vec.name;

    if (!compiled.program) {
        dr.error = "Compiled lens bytecode program is missing";
        return dr;
    }

    Buffer in_buf;
    Buffer ctx_buf;
    if (!parse_json_object(vec.input_json, /*empty_as_empty_obj=*/true, in_buf, dr.error)) {
        return dr;
    }
    if (!vec.ctx_json.empty() &&
        !parse_json_object(vec.ctx_json, /*empty_as_empty_obj=*/false, ctx_buf, dr.error)) {
        return dr;
    }

    Buffer out_buf;
    out_buf.init_object();

    EvalFrame frame;
    LensContext lctx{in_buf.view(), &out_buf, ctx_buf.view()};
    HostContext host;
    host.set(kLensContextHostSlot, &lctx);

    const auto start = std::chrono::steady_clock::now();
    const ExecResult er = BytecodeVM::run(*compiled.program, frame, host, limits.vm_limits);
    dr.elapsed_ns = elapsed_ns_since(start);
    dr.steps_used = er.steps_executed;

    if (!er.ok()) {
        dr.ok = false;
        dr.error = std::string(error_code_str(er.error));
        return dr;
    }
    if (out_buf.size() > limits.max_output_bytes) {
        dr.ok = false;
        dr.error = "OutputLimitExceeded: output buffer size (" + std::to_string(out_buf.size()) +
                   ") exceeds max_output_bytes (" + std::to_string(limits.max_output_bytes) + ")";
        return dr;
    }

    try {
        dr.actual_json = lite3cpp::lite3_json::to_json_string(out_buf);
        dr.ok = true;
    } catch (const std::exception& e) {
        dr.ok = false;
        dr.error = std::string("Output JSON serialization error: ") + e.what();
    }
    return dr;
}

// ============================================================================
// 3. l3kvg.active_type.v1 Evaluator
// ============================================================================

DryRunResult eval_active_type_dry_run(const SynthesisProfile&,
                                      const CompiledArtifact& compiled,
                                      const TestVector& vec,
                                      const BundleExecLimits& limits,
                                      const ActiveType*) {
    DryRunResult dr;
    dr.name = vec.name;

    if (!compiled.active_type) {
        dr.error = "Compiled ActiveType is missing";
        return dr;
    }
    const ActiveType& at = *compiled.active_type;

    Buffer in_buf;
    Buffer ctx_buf;
    if (!parse_json_object(vec.input_json, /*empty_as_empty_obj=*/true, in_buf, dr.error)) {
        return dr;
    }
    if (!vec.ctx_json.empty() &&
        !parse_json_object(vec.ctx_json, /*empty_as_empty_obj=*/false, ctx_buf, dr.error)) {
        return dr;
    }

    const std::string_view op =
        vec.op.empty() ? std::string_view("validate") : std::string_view(vec.op);
    EvalFrame frame;

    const auto start = std::chrono::steady_clock::now();

    if (op == "validate") {
        const ActiveValidationResult vr = at.validate(in_buf.view(), frame, ctx_buf.view());
        dr.elapsed_ns = elapsed_ns_since(start);
        dr.ok = vr.ok;
        dr.actual_json = vr.ok ? "true" : "false";
        if (!vr.ok) {
            dr.error = vr.check_name.empty() ? vr.detail : (vr.check_name + ": " + vr.detail);
        }
        return dr;
    }

    if (op == "property") {
        if (vec.target_name.empty()) {
            dr.elapsed_ns = elapsed_ns_since(start);
            dr.error = "ActiveType property dry-run requires non-empty target_name";
            return dr;
        }
        const ExecResult er =
            at.eval_property(in_buf.view(), vec.target_name, frame, ctx_buf.view());
        dr.elapsed_ns = elapsed_ns_since(start);
        dr.steps_used = er.steps_executed;
        if (!er.ok()) {
            dr.ok = false;
            dr.error = std::string(error_code_str(er.error));
            return dr;
        }
        dr.actual_json = dendron_value_to_json(er.value);
        dr.ok = true;
        return dr;
    }

    if (op == "transition") {
        if (vec.new_state_json.empty()) {
            dr.elapsed_ns = elapsed_ns_since(start);
            dr.error = "ActiveType transition dry-run requires non-empty new_state_json";
            return dr;
        }
        Buffer new_buf;
        if (!parse_json_object(vec.new_state_json, /*empty_as_empty_obj=*/false, new_buf, dr.error)) {
            dr.elapsed_ns = elapsed_ns_since(start);
            return dr;
        }
        const ActiveValidationResult vr =
            at.can_transition(in_buf.view(), new_buf.view(), frame, ctx_buf.view());
        dr.elapsed_ns = elapsed_ns_since(start);
        dr.ok = vr.ok;
        dr.actual_json = vr.ok ? "true" : "false";
        if (!vr.ok) {
            dr.error = vr.check_name.empty() ? vr.detail : (vr.check_name + ": " + vr.detail);
        }
        return dr;
    }

    if (op == "method") {
        if (vec.target_name.empty()) {
            dr.elapsed_ns = elapsed_ns_since(start);
            dr.error = "ActiveType method dry-run requires non-empty target_name";
            return dr;
        }
        Buffer out_buf;
        const ActiveValidationResult vr =
            at.invoke_method(in_buf.view(), vec.target_name, out_buf, frame, ctx_buf.view());
        dr.elapsed_ns = elapsed_ns_since(start);
        if (!vr.ok) {
            dr.ok = false;
            dr.error = vr.check_name.empty() ? vr.detail : (vr.check_name + ": " + vr.detail);
            return dr;
        }
        if (out_buf.size() > limits.max_output_bytes) {
            dr.ok = false;
            dr.error = "OutputLimitExceeded: method output size (" +
                       std::to_string(out_buf.size()) + ") exceeds max_output_bytes (" +
                       std::to_string(limits.max_output_bytes) + ")";
            return dr;
        }
        try {
            dr.actual_json = lite3cpp::lite3_json::to_json_string(out_buf);
            dr.ok = true;
        } catch (const std::exception& e) {
            dr.ok = false;
            dr.error = std::string("Method output JSON serialization error: ") + e.what();
        }
        return dr;
    }

    dr.elapsed_ns = elapsed_ns_since(start);
    dr.error = "Unknown ActiveType dry-run op '" + std::string(op) + "'";
    return dr;
}

SynthesisProfile make_l3kvg_predicate_profile() {
    SynthesisProfile p;
    p.name = std::string(kSynthProfilePredicate);
    p.description =
        "L3KVG shard pushdown read-only boolean predicate over Lite3 records with optional context and bound ActiveType properties";
    p.artifact_kind = ArtifactKind::AstModule;
    p.schema = default_active_schema();
    p.allowed_ops = {
        "core.literal.null",
        "core.literal.bool",
        "core.literal.i64",
        "core.literal.f64",
        "core.literal.str",
        "core.literal.bytes",
        "core.literal.list",
        "core.literal.map",
        "core.logic.all_of",
        "core.logic.any_of",
        "core.logic.not",
        "core.logic.ite",
        "core.cmp.eq",
        "core.cmp.neq",
        "core.cmp.lt",
        "core.cmp.lte",
        "core.cmp.gt",
        "core.cmp.gte",
        "core.cmp.in",
        "core.cmp.prefix",
        "core.cmp.between",
        "core.arith.add",
        "core.arith.sub",
        "core.arith.mul",
        "core.arith.div",
        "core.arith.neg",
        "lite3.lens.get",
        "lite3.lens.has",
        "lite3.lens.ctx_get",
        "lite3.active.prop",
    };
    p.denied_ops = {
        "lite3.lens.set",
        "lite3.lens.set_if_missing",
        "lite3.lens.copy_field",
        "lite3.lens.copy_all",
        "lite3.lens.copy_all_except",
        "lite3.lens.drop",
        "lite3.lens.rename",
        "lite3.lens.mask",
        "core.control.for_each",
        "core.control.delay",
        "core.control.seq",
        "core.control.if",
        "core.control.let",
        "core.control.var",
        "core.control.return",
        "core.control.break",
        "core.control.halt",
        "lite3.active.old_get",
        "lite3.active.old_has",
        "lite3.active.new_get",
        "lite3.active.new_has",
        "lite3.active.old_prop",
        "lite3.active.new_prop",
    };
    p.allowed_root_categories = {NodeCategory::Expr};
    p.expected_root_type = kTypeBool;
    p.min_roots = 1;
    p.max_roots = 1;
    p.exec_limits.vm_limits.max_steps = 10000;
    p.exec_limits.vm_limits.max_depth = 64;
    p.exec_limits.vm_limits.max_loop_iterations = 1000;
    p.exec_limits.max_output_bytes = 65536;
    p.exec_limits.max_bytecode_ops = 4096;
    p.trust_tier = TrustTier::PureReadOnly;
    p.auto_approve_verified = true;
    p.dry_run_evaluator = &eval_predicate_dry_run;
    return p;
}

SynthesisProfile make_l3kvg_lens_profile() {
    SynthesisProfile p;
    p.name = std::string(kSynthProfileLens);
    p.description = "L3KVG pure read-only Lite3 projection and redaction lens";
    p.artifact_kind = ArtifactKind::AstModule;
    p.schema = default_lens_schema();
    p.denied_ops = {"core.control.delay"};
    p.allowed_root_categories = {NodeCategory::Stmt};
    p.expected_root_type = kTypeStmt;
    p.min_roots = 1;
    p.max_roots = 1;
    p.exec_limits.vm_limits.max_steps = 50000;
    p.exec_limits.vm_limits.max_depth = 64;
    p.exec_limits.vm_limits.max_loop_iterations = 5000;
    p.exec_limits.max_output_bytes = 65536;
    p.exec_limits.max_bytecode_ops = 4096;
    p.trust_tier = TrustTier::PureReadOnly;
    p.auto_approve_verified = true;
    p.dry_run_evaluator = &eval_lens_dry_run;
    return p;
}

SynthesisProfile make_l3kvg_active_type_profile() {
    SynthesisProfile p;
    p.name = std::string(kSynthProfileActiveType);
    p.description =
        "L3KVG Active Object type specification with invariants, computed properties, transition guards, and methods";
    p.artifact_kind = ArtifactKind::ActiveTypeSpec;
    p.schema = default_active_schema();
    p.denied_ops = {"core.control.delay"};
    p.min_roots = 1;
    p.max_roots = 1;
    p.exec_limits.vm_limits.max_steps = 50000;
    p.exec_limits.vm_limits.max_depth = 64;
    p.exec_limits.vm_limits.max_loop_iterations = 5000;
    p.exec_limits.max_output_bytes = 65536;
    p.exec_limits.max_bytecode_ops = 4096;
    p.trust_tier = TrustTier::StateMutating;
    p.auto_approve_verified = false;
    p.dry_run_evaluator = &eval_active_type_dry_run;
    return p;
}

}  // namespace

void register_l3kvg_synth_profiles(SynthesisRegistry& reg) {
    auto register_if_absent = [&](SynthesisProfile prof) {
        if (!reg.find(prof.name)) {
            (void)reg.register_profile(std::move(prof));
        }
    };
    register_if_absent(make_l3kvg_predicate_profile());
    register_if_absent(make_l3kvg_lens_profile());
    register_if_absent(make_l3kvg_active_type_profile());
}

Result<std::shared_ptr<const CompiledShardPredicate>> compile_verified_predicate_bundle(
    lite3cpp::BufferView bundle_view,
    const IBundleSealer& sealer,
    UnpackOptions opts,
    const ActiveType* active_type) {
    try {
        // Production execution strictly requires APPROVED bundles; ignore any caller override.
        opts.allow_verified_only = false;

        auto schema = default_active_schema();
        auto unpacked = unpack_verified_bundle(
            bundle_view, kSynthProfilePredicate, schema->fingerprint(), sealer, opts);
        if (!unpacked.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                unpacked.diagnostics());
        }

        const VerifiedBundleView& view = unpacked.value();
        if (view.lifecycle.status != BundleStatus::Approved) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(make_error(
                ErrorCode::DomainValidationFailed,
                "Predicate bundle must have APPROVED lifecycle status"));
        }
        if (view.artifact_kind != ArtifactKind::AstModule) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(make_error(
                ErrorCode::DomainValidationFailed,
                "Predicate bundle artifact_kind mismatch (expected ast_module, got " +
                    std::string(artifact_kind_name(view.artifact_kind)) + ")"));
        }
        if (view.payload_bytes.empty()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(make_error(
                ErrorCode::WireDecodeError,
                "Predicate bundle payload_lite3 is empty"));
        }

        const Buffer payload_buf =
            Buffer::from_view(view.payload_bytes.data(), view.payload_bytes.size());
        auto compiled = CompiledShardPredicate::compile_lite3(
            payload_buf, schema, view.exec_limits.vm_limits, active_type);
        if (!compiled.ok()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
                compiled.diagnostics());
        }

        const auto& pred = compiled.value();
        if (!pred || !pred->program()) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(make_error(
                ErrorCode::DomainValidationFailed,
                "Compiled shard predicate program is missing"));
        }
        if (pred->program()->code.size() > view.exec_limits.max_bytecode_ops) {
            return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(make_error(
                ErrorCode::DomainValidationFailed,
                "Compiled shard predicate bytecode ops (" +
                    std::to_string(pred->program()->code.size()) +
                    ") exceed bundle max_bytecode_ops (" +
                    std::to_string(view.exec_limits.max_bytecode_ops) + ")"));
        }

        return Result<std::shared_ptr<const CompiledShardPredicate>>::success(pred);
    } catch (const lite3cpp::exception& e) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
            make_error(ErrorCode::WireDecodeError, e.what()));
    } catch (const std::exception& e) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
            make_error(ErrorCode::WireDecodeError, e.what()));
    } catch (...) {
        return Result<std::shared_ptr<const CompiledShardPredicate>>::failure(
            make_error(ErrorCode::WireDecodeError,
                       "Unknown exception compiling verified predicate bundle"));
    }
}

}  // namespace l3kvg
