#include "privdex/service/query_protocol.h"

#include <iostream>
#include <string>
#include <unordered_set>

#include "privdex/execution/query_executor.h"
#include "privdex/mpc/backend.h"
#include "privdex/service/gateway.h"

using json = nlohmann::json;

namespace privdex
{

namespace
{

std::string physical_op_wire_name(PhysicalOp op)
{
    switch (op)
    {
    case PhysicalOp::kScan:         return "scan";
    case PhysicalOp::kFilterEq:     return "filter_eq";
    case PhysicalOp::kFilterLess:   return "filter_less";
    case PhysicalOp::kProject:      return "project";
    case PhysicalOp::kCount:        return "count";
    case PhysicalOp::kCountSecret:  return "count_secret";
    case PhysicalOp::kCountStar:    return "count_star";
    case PhysicalOp::kSum:          return "sum";
    case PhysicalOp::kSumSecret:    return "sum_secret";
    case PhysicalOp::kMaskedSum:    return "masked_sum";
    case PhysicalOp::kMaskedSumSecret: return "masked_sum_secret";
    case PhysicalOp::kRevealScalar: return "reveal_scalar";
    case PhysicalOp::kMaskAnd:      return "mask_and";
    case PhysicalOp::kBoolNot:      return "bool_not";
    case PhysicalOp::kAvgFinalize:  return "avg_finalize";
    case PhysicalOp::kArithAdd:     return "arith_add";
    case PhysicalOp::kArithSub:     return "arith_sub";
    case PhysicalOp::kArithMul:     return "arith_mul";
    case PhysicalOp::kArithEqual:   return "arith_equal";
    case PhysicalOp::kArithLess:    return "arith_less";
    case PhysicalOp::kBroadcastScalar: return "broadcast_scalar";
    case PhysicalOp::kArithToBoolMask: return "arith_to_bool_mask";
    case PhysicalOp::kArithDivConst: return "arith_div_const";
    case PhysicalOp::kArithDiv:     return "arith_div";
    case PhysicalOp::kMaskOr:       return "mask_or";
    case PhysicalOp::kIndexGather:  return "index_gather";
    case PhysicalOp::kMaterializedJoinEq: return "materialized_join_eq";
    case PhysicalOp::kOrqJoinAgg:      return "orq_join_agg";
    case PhysicalOp::kOrqJoin:         return "orq_join";
    case PhysicalOp::kOrqGroupAggregate: return "orq_group_aggregate";
    case PhysicalOp::kOrqCountDistinct: return "orq_count_distinct";
    case PhysicalOp::kOrqCompact:       return "orq_compact";
    case PhysicalOp::kConcatBool:         return "concat_bool";
    }
    return "unknown";
}

bool parse_physical_op(const std::string& text, PhysicalOp& out)
{
    if (text == "scan") { out = PhysicalOp::kScan; return true; }
    if (text == "filter_eq") { out = PhysicalOp::kFilterEq; return true; }
    if (text == "filter_less") { out = PhysicalOp::kFilterLess; return true; }
    if (text == "project") { out = PhysicalOp::kProject; return true; }
    if (text == "count") { out = PhysicalOp::kCount; return true; }
    if (text == "count_secret") { out = PhysicalOp::kCountSecret; return true; }
    if (text == "count_star") { out = PhysicalOp::kCountStar; return true; }
    if (text == "sum") { out = PhysicalOp::kSum; return true; }
    if (text == "sum_secret") { out = PhysicalOp::kSumSecret; return true; }
    if (text == "masked_sum") { out = PhysicalOp::kMaskedSum; return true; }
    if (text == "masked_sum_secret") { out = PhysicalOp::kMaskedSumSecret; return true; }
    if (text == "reveal_scalar") { out = PhysicalOp::kRevealScalar; return true; }
    if (text == "mask_and") { out = PhysicalOp::kMaskAnd; return true; }
    if (text == "bool_not") { out = PhysicalOp::kBoolNot; return true; }
    if (text == "avg_finalize") { out = PhysicalOp::kAvgFinalize; return true; }
    if (text == "arith_add") { out = PhysicalOp::kArithAdd; return true; }
    if (text == "arith_sub") { out = PhysicalOp::kArithSub; return true; }
    if (text == "arith_mul") { out = PhysicalOp::kArithMul; return true; }
    if (text == "arith_equal") { out = PhysicalOp::kArithEqual; return true; }
    if (text == "arith_less") { out = PhysicalOp::kArithLess; return true; }
    if (text == "broadcast_scalar") { out = PhysicalOp::kBroadcastScalar; return true; }
    if (text == "arith_to_bool_mask") { out = PhysicalOp::kArithToBoolMask; return true; }
    if (text == "arith_div_const") { out = PhysicalOp::kArithDivConst; return true; }
    if (text == "arith_div") { out = PhysicalOp::kArithDiv; return true; }
    if (text == "mask_or") { out = PhysicalOp::kMaskOr; return true; }
    if (text == "index_gather") { out = PhysicalOp::kIndexGather; return true; }
    if (text == "materialized_join_eq") { out = PhysicalOp::kMaterializedJoinEq; return true; }
    if (text == "orq_join_agg") { out = PhysicalOp::kOrqJoinAgg; return true; }
    if (text == "orq_join") { out = PhysicalOp::kOrqJoin; return true; }
    if (text == "orq_group_aggregate") { out = PhysicalOp::kOrqGroupAggregate; return true; }
    if (text == "orq_count_distinct") { out = PhysicalOp::kOrqCountDistinct; return true; }
    if (text == "orq_compact") { out = PhysicalOp::kOrqCompact; return true; }
    if (text == "concat_bool") { out = PhysicalOp::kConcatBool; return true; }
    return false;
}

std::string physical_aggregate_kind_wire_name(PhysicalAggregateKind kind)
{
    switch (kind)
    {
    case PhysicalAggregateKind::kCount: return "count";
    case PhysicalAggregateKind::kSum:   return "sum";
    case PhysicalAggregateKind::kMin:   return "min";
    case PhysicalAggregateKind::kMax:   return "max";
    }
    return "unknown";
}

bool parse_physical_aggregate_kind(const std::string& text,
                                   PhysicalAggregateKind& out)
{
    if (text == "count") { out = PhysicalAggregateKind::kCount; return true; }
    if (text == "sum") { out = PhysicalAggregateKind::kSum; return true; }
    if (text == "min") { out = PhysicalAggregateKind::kMin; return true; }
    if (text == "max") { out = PhysicalAggregateKind::kMax; return true; }
    return false;
}

bool decode_lowered_plan(const json& plan_msg, LoweredPlan& out, std::string& error)
{
    out = {};
    out.is_aggregate = plan_msg.value("is_aggregate", false);
    out.validity_step = plan_msg.value("validity_step", std::string{});

    if (!plan_msg.contains("steps") || !plan_msg["steps"].is_array())
    {
        error = "lowered plan payload missing 'steps' array";
        return false;
    }
    if (!plan_msg.contains("results") || !plan_msg["results"].is_array())
    {
        error = "lowered plan payload missing 'results' array";
        return false;
    }

    for (const auto& sj : plan_msg["steps"])
    {
        PhysicalOp op{};
        const std::string op_text = sj.value("op", "");
        if (!parse_physical_op(op_text, op))
        {
            error = "unknown physical op '" + op_text + "'";
            return false;
        }

        LoweredStep step;
        step.op = op;
        step.output = sj.value("output", "");
        step.table = sj.value("table", "");
        step.column = sj.value("column", "");
        step.input = sj.value("input", "");
        step.input_b = sj.value("input_b", "");
        step.literal = sj.value("literal", int64_t{0});
        step.bit_width = sj.value("bit_width", 32);
        step.static_value = sj.value("static_value", int64_t{0});
        auto read_string_array = [&](const char* field,
                                     std::vector<std::string>& dest)
        {
            if (sj.contains(field) && sj[field].is_array())
            {
                for (const auto& v : sj[field])
                {
                    dest.push_back(v.get<std::string>());
                }
            }
        };

        // kIndexGather-specific fields. Absent for all other ops.
        step.auxiliary_name = sj.value("auxiliary_name", "");
        if (sj.contains("gather_columns") && sj["gather_columns"].is_array())
        {
            for (const auto& c : sj["gather_columns"])
            {
                step.gather_columns.push_back(c.get<std::string>());
            }
        }
        if (sj.contains("gather_outputs") && sj["gather_outputs"].is_array())
        {
            for (const auto& c : sj["gather_outputs"])
            {
                step.gather_outputs.push_back(c.get<std::string>());
            }
        }
        if (sj.contains("windows") && sj["windows"].is_array())
        {
            for (const auto& w : sj["windows"])
            {
                if (w.is_array() && w.size() == 2)
                {
                    step.windows.emplace_back(w[0].get<int64_t>(),
                                              w[1].get<int64_t>());
                }
            }
        }

        step.left_validity_input = sj.value("left_validity_input", "");
        step.left_key_input = sj.value("left_key_input", "");
        step.right_validity_input = sj.value("right_validity_input", "");
        step.right_key_input = sj.value("right_key_input", "");
        read_string_array("left_payload_inputs", step.left_payload_inputs);
        read_string_array("left_payload_outputs", step.left_payload_outputs);
        read_string_array("right_payload_inputs", step.right_payload_inputs);
        read_string_array("right_payload_outputs", step.right_payload_outputs);
        step.join_row_bound = sj.value("join_row_bound", int64_t{0});
        read_string_array("orq_left_payload_inputs",
                          step.orq_left_payload_inputs);
        read_string_array("orq_left_payload_outputs",
                          step.orq_left_payload_outputs);
        read_string_array("orq_aggregate_inputs",
                          step.orq_aggregate_inputs);
        read_string_array("orq_aggregate_outputs",
                          step.orq_aggregate_outputs);
        if (sj.contains("orq_aggregate_kinds")
            && sj["orq_aggregate_kinds"].is_array())
        {
            for (const auto& v : sj["orq_aggregate_kinds"])
            {
                PhysicalAggregateKind kind{};
                const std::string text = v.get<std::string>();
                if (!parse_physical_aggregate_kind(text, kind))
                {
                    error = "unknown ORQ aggregate kind '" + text + "'";
                    return false;
                }
                step.orq_aggregate_kinds.push_back(kind);
            }
        }
        read_string_array("orqjoin_left_key_inputs",
                          step.orqjoin_left_key_inputs);
        read_string_array("orqjoin_right_key_inputs",
                          step.orqjoin_right_key_inputs);
        step.orqjoin_left_validity_input =
            sj.value("orqjoin_left_validity_input", "");
        step.orqjoin_right_validity_input =
            sj.value("orqjoin_right_validity_input", "");
        read_string_array("orqjoin_left_payload_inputs",
                          step.orqjoin_left_payload_inputs);
        read_string_array("orqjoin_left_payload_outputs",
                          step.orqjoin_left_payload_outputs);
        read_string_array("orqjoin_right_payload_inputs",
                          step.orqjoin_right_payload_inputs);
        read_string_array("orqjoin_right_payload_outputs",
                          step.orqjoin_right_payload_outputs);
        read_string_array("orqjoin_key_outputs", step.orqjoin_key_outputs);
        step.orqjoin_row_bound = sj.value("orqjoin_row_bound", int64_t{0});
        step.orqjoin_join_type = sj.value("orqjoin_join_type", std::string{"inner"});
        read_string_array("orqgroup_key_inputs", step.orqgroup_key_inputs);
        read_string_array("orqgroup_key_outputs", step.orqgroup_key_outputs);
        step.orqgroup_validity_input =
            sj.value("orqgroup_validity_input", "");
        step.orqgroup_input_presorted =
            sj.value("orqgroup_input_presorted", false);
        read_string_array("orqgroup_aggregate_inputs",
                          step.orqgroup_aggregate_inputs);
        read_string_array("orqgroup_aggregate_outputs",
                          step.orqgroup_aggregate_outputs);
        if (sj.contains("orqgroup_aggregate_kinds")
            && sj["orqgroup_aggregate_kinds"].is_array())
        {
            for (const auto& v : sj["orqgroup_aggregate_kinds"])
            {
                PhysicalAggregateKind kind{};
                const std::string text = v.get<std::string>();
                if (!parse_physical_aggregate_kind(text, kind))
                {
                    error = "unknown ORQ group aggregate kind '" + text + "'";
                    return false;
                }
                step.orqgroup_aggregate_kinds.push_back(kind);
            }
        }
        read_string_array("orqcd_key_inputs", step.orqcd_key_inputs);
        read_string_array("orqcd_key_outputs", step.orqcd_key_outputs);
        step.orqcd_distinct_input = sj.value("orqcd_distinct_input", "");
        step.orqcd_validity_input = sj.value("orqcd_validity_input", "");
        step.orqcd_output = sj.value("orqcd_output", "");
        step.orqcompact_validity_input =
            sj.value("orqcompact_validity_input", "");
        read_string_array("orqcompact_carry_inputs",
                          step.orqcompact_carry_inputs);
        read_string_array("orqcompact_carry_outputs",
                          step.orqcompact_carry_outputs);
        step.orqcompact_limit = sj.value("orqcompact_limit", int64_t{0});
        if (sj.contains("concat_inputs") && sj["concat_inputs"].is_array())
        {
            for (const auto& v : sj["concat_inputs"])
            {
                step.concat_inputs.push_back(v.get<std::string>());
            }
        }
        out.steps.push_back(std::move(step));
    }

    // Strict validation: every step's input references must name an output
    // defined earlier in the plan. This catches malformed server-bound
    // payloads before the executor dereferences them.
    {
        std::unordered_set<std::string> defined;
        defined.reserve(out.steps.size());
        auto validate_ref = [&](const std::string& ref,
                                const std::string& field,
                                size_t step_index) -> bool
        {
            if (ref.empty()) return true;
            if (defined.count(ref) > 0) return true;
            error = "step " + std::to_string(step_index) + " field '"
                  + field + "' references unknown step '" + ref + "'";
            return false;
        };
        for (size_t i = 0; i < out.steps.size(); ++i)
        {
            const auto& s = out.steps[i];
            switch (s.op)
            {
            case PhysicalOp::kMaterializedJoinEq:
                if (!validate_ref(s.left_validity_input,
                                  "left_validity_input", i)) return false;
                if (!validate_ref(s.left_key_input,
                                  "left_key_input", i)) return false;
                if (!validate_ref(s.right_validity_input,
                                  "right_validity_input", i)) return false;
                if (!validate_ref(s.right_key_input,
                                  "right_key_input", i)) return false;
                for (const auto& p : s.left_payload_inputs)
                {
                    if (!validate_ref(p, "left_payload_inputs", i))
                        return false;
                }
                for (const auto& p : s.right_payload_inputs)
                {
                    if (!validate_ref(p, "right_payload_inputs", i))
                        return false;
                }
                if (s.left_payload_inputs.size()
                    != s.left_payload_outputs.size()
                    || s.right_payload_inputs.size()
                       != s.right_payload_outputs.size())
                {
                    error = "step " + std::to_string(i)
                          + " materialized join payload input/output size mismatch";
                    return false;
                }
                if (s.join_row_bound < 0)
                {
                    error = "step " + std::to_string(i)
                          + " materialized join has negative public row bound";
                    return false;
                }
                break;
            case PhysicalOp::kOrqJoinAgg:
                if (!validate_ref(s.left_validity_input,
                                  "left_validity_input", i)) return false;
                if (!validate_ref(s.left_key_input,
                                  "left_key_input", i)) return false;
                if (!validate_ref(s.right_validity_input,
                                  "right_validity_input", i)) return false;
                if (!validate_ref(s.right_key_input,
                                  "right_key_input", i)) return false;
                for (const auto& p : s.orq_left_payload_inputs)
                {
                    if (!validate_ref(p, "orq_left_payload_inputs", i))
                        return false;
                }
                for (size_t ai = 0; ai < s.orq_aggregate_inputs.size(); ++ai)
                {
                    if (ai < s.orq_aggregate_kinds.size()
                        && s.orq_aggregate_kinds[ai]
                           == PhysicalAggregateKind::kCount)
                    {
                        continue;
                    }
                    if (!validate_ref(s.orq_aggregate_inputs[ai],
                                      "orq_aggregate_inputs", i))
                    {
                        return false;
                    }
                }
                if (s.orq_left_payload_inputs.size()
                    != s.orq_left_payload_outputs.size()
                    || s.orq_aggregate_kinds.size()
                       != s.orq_aggregate_inputs.size()
                    || s.orq_aggregate_kinds.size()
                       != s.orq_aggregate_outputs.size())
                {
                    error = "step " + std::to_string(i)
                          + " ORQ join-agg payload/spec size mismatch";
                    return false;
                }
                break;
            case PhysicalOp::kOrqJoin:
                if (!validate_ref(s.orqjoin_left_validity_input,
                                  "orqjoin_left_validity_input", i))
                    return false;
                if (!validate_ref(s.orqjoin_right_validity_input,
                                  "orqjoin_right_validity_input", i))
                    return false;
                for (const auto& p : s.orqjoin_left_key_inputs)
                    if (!validate_ref(p, "orqjoin_left_key_inputs", i))
                        return false;
                for (const auto& p : s.orqjoin_right_key_inputs)
                    if (!validate_ref(p, "orqjoin_right_key_inputs", i))
                        return false;
                for (const auto& p : s.orqjoin_left_payload_inputs)
                    if (!validate_ref(p, "orqjoin_left_payload_inputs", i))
                        return false;
                for (const auto& p : s.orqjoin_right_payload_inputs)
                    if (!validate_ref(p, "orqjoin_right_payload_inputs", i))
                        return false;
                if (s.orqjoin_left_key_inputs.empty()
                    || s.orqjoin_left_key_inputs.size()
                       != s.orqjoin_right_key_inputs.size()
                    || s.orqjoin_left_key_inputs.size()
                       != s.orqjoin_key_outputs.size()
                    || s.orqjoin_left_payload_inputs.size()
                       != s.orqjoin_left_payload_outputs.size()
                    || s.orqjoin_right_payload_inputs.size()
                       != s.orqjoin_right_payload_outputs.size())
                {
                    error = "step " + std::to_string(i)
                          + " ORQ join key/payload size mismatch";
                    return false;
                }
                if (s.orqjoin_row_bound < 0)
                {
                    error = "step " + std::to_string(i)
                          + " ORQ join has negative public row bound";
                    return false;
                }
                break;
            case PhysicalOp::kOrqGroupAggregate:
                if (!validate_ref(s.orqgroup_validity_input,
                                  "orqgroup_validity_input", i))
                    return false;
                for (const auto& p : s.orqgroup_key_inputs)
                    if (!validate_ref(p, "orqgroup_key_inputs", i))
                        return false;
                for (size_t ai = 0; ai < s.orqgroup_aggregate_inputs.size();
                     ++ai)
                {
                    if (ai < s.orqgroup_aggregate_kinds.size()
                        && s.orqgroup_aggregate_kinds[ai]
                           == PhysicalAggregateKind::kCount)
                    {
                        continue;
                    }
                    if (!validate_ref(s.orqgroup_aggregate_inputs[ai],
                                      "orqgroup_aggregate_inputs", i))
                        return false;
                }
                // Empty group keys are valid: a scalar reduction (MIN/MAX or
                // COUNT(DISTINCT) without GROUP BY) runs as one group over all
                // valid rows. Only the size-pairing invariants must hold.
                if (s.orqgroup_key_inputs.size()
                       != s.orqgroup_key_outputs.size()
                    || s.orqgroup_aggregate_kinds.size()
                       != s.orqgroup_aggregate_inputs.size()
                    || s.orqgroup_aggregate_kinds.size()
                       != s.orqgroup_aggregate_outputs.size()
                    || s.orqgroup_aggregate_kinds.empty())
                {
                    error = "step " + std::to_string(i)
                          + " ORQ group aggregate key/agg size mismatch";
                    return false;
                }
                break;
            case PhysicalOp::kOrqCountDistinct:
                if (!validate_ref(s.orqcd_validity_input,
                                  "orqcd_validity_input", i))
                    return false;
                for (const auto& p : s.orqcd_key_inputs)
                    if (!validate_ref(p, "orqcd_key_inputs", i)) return false;
                if (!validate_ref(s.orqcd_distinct_input,
                                  "orqcd_distinct_input", i)) return false;
                if (s.orqcd_key_inputs.size() != s.orqcd_key_outputs.size()
                    || s.orqcd_output.empty())
                {
                    error = "step " + std::to_string(i)
                          + " ORQ count-distinct key/output mismatch";
                    return false;
                }
                break;
            case PhysicalOp::kOrqCompact:
                if (!validate_ref(s.orqcompact_validity_input,
                                  "orqcompact_validity_input", i))
                    return false;
                for (const auto& p : s.orqcompact_carry_inputs)
                    if (!validate_ref(p, "orqcompact_carry_inputs", i))
                        return false;
                if (s.orqcompact_carry_inputs.size()
                        != s.orqcompact_carry_outputs.size()
                    || s.orqcompact_validity_input.empty()
                    || s.output.empty() || s.orqcompact_limit <= 0)
                {
                    error = "step " + std::to_string(i)
                          + " ORQ compact carry/limit mismatch";
                    return false;
                }
                break;
            case PhysicalOp::kConcatBool:
                for (const auto& p : s.concat_inputs)
                {
                    if (!validate_ref(p, "concat_inputs", i)) return false;
                }
                break;
            default:
                break;
            }

            // Register every output published by this step.
            if (!s.output.empty()) defined.insert(s.output);
            for (const auto& g : s.gather_outputs) defined.insert(g);
            for (const auto& r : s.left_payload_outputs)
                defined.insert(r);
            for (const auto& r : s.right_payload_outputs)
                defined.insert(r);
            for (const auto& r : s.orq_left_payload_outputs)
                defined.insert(r);
            for (const auto& r : s.orq_aggregate_outputs)
                defined.insert(r);
            for (const auto& r : s.orqjoin_left_payload_outputs)
                defined.insert(r);
            for (const auto& r : s.orqjoin_right_payload_outputs)
                defined.insert(r);
            for (const auto& r : s.orqjoin_key_outputs)
                defined.insert(r);
            for (const auto& r : s.orqgroup_key_outputs)
                defined.insert(r);
            for (const auto& r : s.orqgroup_aggregate_outputs)
                defined.insert(r);
            for (const auto& r : s.orqcd_key_outputs)
                defined.insert(r);
            if (!s.orqcd_output.empty()) defined.insert(s.orqcd_output);
            for (const auto& r : s.orqcompact_carry_outputs)
                defined.insert(r);
        }
    }

    for (const auto& rj : plan_msg["results"])
    {
        LoweredResult result;
        result.step = rj.value("step", "");
        result.alias = rj.value("alias", "");
        out.results.push_back(std::move(result));
    }

    return true;
}

} // anonymous namespace

json encode_lowered_plan_for_servers(const LoweredPlan& plan)
{
    json j;
    j["type"] = "lowered_plan";
    j["is_aggregate"] = plan.is_aggregate;
    j["validity_step"] = plan.validity_step;
    j["steps"] = json::array();
    for (const auto& step : plan.steps)
    {
        json sj{
            {"op", physical_op_wire_name(step.op)},
            {"output", step.output},
            {"table", step.table},
            {"column", step.column},
            {"input", step.input},
            {"input_b", step.input_b},
            {"literal", step.literal},
            {"bit_width", step.bit_width},
            {"static_value", step.static_value},
        };
        if (step.op == PhysicalOp::kIndexGather)
        {
            sj["auxiliary_name"] = step.auxiliary_name;
            sj["gather_columns"] = step.gather_columns;
            sj["gather_outputs"] = step.gather_outputs;
            json wins = json::array();
            for (const auto& [off, sz] : step.windows)
            {
                wins.push_back(json::array({off, sz}));
            }
            sj["windows"] = std::move(wins);
        }
        // Emit only the fields that belong to each op so the wire payload
        // stays minimal.
        switch (step.op)
        {
        case PhysicalOp::kMaterializedJoinEq:
            sj["left_validity_input"] = step.left_validity_input;
            sj["left_key_input"] = step.left_key_input;
            sj["right_validity_input"] = step.right_validity_input;
            sj["right_key_input"] = step.right_key_input;
            sj["left_payload_inputs"] = step.left_payload_inputs;
            sj["left_payload_outputs"] = step.left_payload_outputs;
            sj["right_payload_inputs"] = step.right_payload_inputs;
            sj["right_payload_outputs"] = step.right_payload_outputs;
            sj["join_row_bound"] = step.join_row_bound;
            break;
        case PhysicalOp::kOrqJoinAgg:
        {
            sj["left_validity_input"] = step.left_validity_input;
            sj["left_key_input"] = step.left_key_input;
            sj["right_validity_input"] = step.right_validity_input;
            sj["right_key_input"] = step.right_key_input;
            sj["orq_left_payload_inputs"] = step.orq_left_payload_inputs;
            sj["orq_left_payload_outputs"] = step.orq_left_payload_outputs;
            json kinds = json::array();
            for (const auto kind : step.orq_aggregate_kinds)
            {
                kinds.push_back(physical_aggregate_kind_wire_name(kind));
            }
            sj["orq_aggregate_kinds"] = std::move(kinds);
            sj["orq_aggregate_inputs"] = step.orq_aggregate_inputs;
            sj["orq_aggregate_outputs"] = step.orq_aggregate_outputs;
            break;
        }
        case PhysicalOp::kOrqJoin:
            sj["orqjoin_left_key_inputs"] = step.orqjoin_left_key_inputs;
            sj["orqjoin_right_key_inputs"] = step.orqjoin_right_key_inputs;
            sj["orqjoin_left_validity_input"] = step.orqjoin_left_validity_input;
            sj["orqjoin_right_validity_input"] =
                step.orqjoin_right_validity_input;
            sj["orqjoin_left_payload_inputs"] = step.orqjoin_left_payload_inputs;
            sj["orqjoin_left_payload_outputs"] =
                step.orqjoin_left_payload_outputs;
            sj["orqjoin_right_payload_inputs"] =
                step.orqjoin_right_payload_inputs;
            sj["orqjoin_right_payload_outputs"] =
                step.orqjoin_right_payload_outputs;
            sj["orqjoin_key_outputs"] = step.orqjoin_key_outputs;
            sj["orqjoin_row_bound"] = step.orqjoin_row_bound;
            sj["orqjoin_join_type"] = step.orqjoin_join_type;
            break;
        case PhysicalOp::kOrqGroupAggregate:
        {
            sj["orqgroup_key_inputs"] = step.orqgroup_key_inputs;
            sj["orqgroup_key_outputs"] = step.orqgroup_key_outputs;
            sj["orqgroup_validity_input"] = step.orqgroup_validity_input;
            sj["orqgroup_input_presorted"] = step.orqgroup_input_presorted;
            json kinds = json::array();
            for (const auto kind : step.orqgroup_aggregate_kinds)
            {
                kinds.push_back(physical_aggregate_kind_wire_name(kind));
            }
            sj["orqgroup_aggregate_kinds"] = std::move(kinds);
            sj["orqgroup_aggregate_inputs"] = step.orqgroup_aggregate_inputs;
            sj["orqgroup_aggregate_outputs"] = step.orqgroup_aggregate_outputs;
            break;
        }
        case PhysicalOp::kOrqCountDistinct:
            sj["orqcd_key_inputs"] = step.orqcd_key_inputs;
            sj["orqcd_key_outputs"] = step.orqcd_key_outputs;
            sj["orqcd_distinct_input"] = step.orqcd_distinct_input;
            sj["orqcd_validity_input"] = step.orqcd_validity_input;
            sj["orqcd_output"] = step.orqcd_output;
            break;
        case PhysicalOp::kOrqCompact:
            sj["orqcompact_validity_input"] = step.orqcompact_validity_input;
            sj["orqcompact_carry_inputs"] = step.orqcompact_carry_inputs;
            sj["orqcompact_carry_outputs"] = step.orqcompact_carry_outputs;
            sj["orqcompact_limit"] = step.orqcompact_limit;
            break;
        case PhysicalOp::kConcatBool:
            sj["concat_inputs"] = step.concat_inputs;
            break;
        default:
            break;
        }
        j["steps"].push_back(std::move(sj));
    }

    j["results"] = json::array();
    for (const auto& result : plan.results)
    {
        json rj;
        rj["step"] = result.step;
        rj["alias"] = result.alias;
        j["results"].push_back(std::move(rj));
    }

    return j;
}

QueryResult run_lowered_plan_gateway(const LoweredPlan& plan)
{
    Gateway::notify_servers_sync(encode_lowered_plan_for_servers(plan).dump());
    // Past this point the server ranks are executing the plan; an exception
    // here would leave them blocked inside an MPC collective with no in-band
    // way to report the failure, so terminate the whole job instead.
    try
    {
        QueryResult result = execute_lowered_plan(plan);
        return result;
    }
    catch (const std::exception& e)
    {
        mpc_backend::abort_job(std::string("gateway plan execution threw: ")
                               + e.what());
    }
}

void run_lowered_plan_server(const json& plan_msg)
{
    LoweredPlan plan;
    std::string error;
    if (!decode_lowered_plan(plan_msg, plan, error))
    {
        // The gateway encoded this plan with the same binary's encoder, so a
        // decode failure is a software bug. Returning here would diverge from
        // the gateway (which proceeds into the MPC collective) and deadlock
        // all three ranks; fail the job loudly instead.
        mpc_backend::abort_job("lowered plan decode failed: " + error);
    }

    try
    {
        QueryResult result = execute_lowered_plan(plan);
        if (!result.ok)
        {
            std::cerr << "[server " << mpc_backend::rank()
                      << "] lowered plan execution failed: "
                      << result.error << "\n";
        }
    }
    catch (const std::exception& e)
    {
        mpc_backend::abort_job(std::string("server plan execution threw: ")
                               + e.what());
    }
}

std::string encode_query_result_envelope(const QueryResult& result,
                                         int64_t elapsed_ms)
{
    json out;
    if (result.ok)
    {
        out["status"] = "ok";
        out["result"]["columns"] = json::array();
        for (const auto& column : result.columns)
        {
            out["result"]["columns"].push_back({
                {"name", column.name},
                {"type", column.type},
            });
        }

        out["result"]["rows"] = json::array();
        for (const auto& row : result.rows)
        {
            json encoded_row = json::array();
            for (const auto& cell : row)
            {
                if (auto* iv = std::get_if<int64_t>(&cell))
                {
                    encoded_row.push_back(*iv);
                }
                else if (auto* sv = std::get_if<std::string>(&cell))
                {
                    encoded_row.push_back(*sv);
                }
            }
            out["result"]["rows"].push_back(std::move(encoded_row));
        }
    }
    else
    {
        out["status"] = "error";
        out["code"] = result.error_code.empty() ? "EXEC_ERROR"
                                                : result.error_code;
        out["message"] = result.error;
    }

    out["elapsed_ms"] = elapsed_ms;
    return out.dump();
}

} // namespace privdex
