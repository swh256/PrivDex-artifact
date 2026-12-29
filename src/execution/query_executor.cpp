#include "privdex/execution/query_executor.h"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "privdex/catalog/catalog.h"
#include "privdex/execution/operators.h"
#include "privdex/execution/sec_opac.h"
#include "privdex/mpc/backend.h"


namespace privdex
{

namespace
{

constexpr int kScalarWidth = 64;

struct RuntimeValue
{
    std::variant<SecColumn, int64_t> value;
};

QueryResult make_error_result(std::string code, std::string message)
{
    QueryResult r;
    r.ok = false;
    r.error_code = std::move(code);
    r.error = std::move(message);
    return r;
}

bool require_column_value(const std::unordered_map<std::string, RuntimeValue>& values,
                          const std::string& name,
                          const SecColumn*& out,
                          std::string& error)
{
    auto it = values.find(name);
    if (it == values.end())
    {
        error = "missing step output '" + name + "'";
        return false;
    }
    out = std::get_if<SecColumn>(&it->second.value);
    if (!out)
    {
        error = "step output '" + name + "' is not a column value";
        return false;
    }
    return true;
}

bool require_scalar_value(const std::unordered_map<std::string, RuntimeValue>& values,
                          const std::string& name,
                          int64_t& out,
                          std::string& error)
{
    auto it = values.find(name);
    if (it == values.end())
    {
        error = "missing step output '" + name + "'";
        return false;
    }
    auto scalar = std::get_if<int64_t>(&it->second.value);
    if (!scalar)
    {
        error = "step output '" + name + "' is not a scalar value";
        return false;
    }
    out = *scalar;
    return true;
}

bool require_bool_column(const SecColumn& col,
                         const std::string& op_name,
                         std::string& error)
{
    if (col.domain != ShareDomain::kBool)
    {
        error = op_name + " requires a bool-domain column but got '"
              + col.name + "'";
        return false;
    }
    return true;
}

std::vector<int64_t> reconstruct_column_collective(const SecColumn& col)
{
    std::vector<int64_t> shares;
    if (mpc_backend::is_server())
    {
        shares = col.shares;
    }

    if (col.domain == ShareDomain::kArith)
    {
        return mpc_backend::arith_reconstruct(shares, col.bit_width);
    }
    return mpc_backend::bool_reconstruct(shares, col.bit_width);
}

int64_t secure_sum_collective(const SecColumn& col)
{
    return sec_reveal_scalar(sec_sum_secret(col));
}

int64_t secure_masked_sum_collective(const SecColumn& mask,
                                     const SecColumn& col,
                                     std::string& error)
{
    if (!require_bool_column(mask, "masked SUM", error))
    {
        return 0;
    }
    if (mask.row_count != col.row_count)
    {
        error = "masked SUM requires equally sized inputs";
        return 0;
    }

    return sec_reveal_scalar(sec_masked_sum_secret(mask, col));
}

/// Run the steps in plan order; every rank runs the same sequence. Returns the
/// error result of the first step that fails, else nullopt.
std::optional<QueryResult> run_steps(
    const LoweredPlan& plan,
    std::unordered_map<std::string, RuntimeValue>& values)
{
    for (const auto& step : plan.steps)
    {
        std::string error;

        switch (step.op)
        {
        case PhysicalOp::kScan:
        {
            if (step.table.empty())
            {
                // Literal broadcast: deferred expansion. Store the literal
                // value so arithmetic operators can expand to match the
                // peer operand's row count.
                SecColumn lit;
                lit.name = step.output;
                lit.domain = ShareDomain::kBool;
                lit.bit_width = kScalarWidth;
                lit.row_count = 0;
                if (mpc_backend::is_client())
                {
                    lit.shares = {step.static_value};
                }
                values[step.output] = {std::move(lit)};
            }
            else
            {
                values[step.output] = {sec_scan(step.table, step.column)};
            }
            break;
        }

        case PhysicalOp::kFilterEq:
        case PhysicalOp::kFilterLess:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_bool_column(*input, "filter", error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn out = (step.op == PhysicalOp::kFilterEq)
                ? sec_filter_eq(*input, step.literal)
                : sec_filter_less(*input, step.literal);
            values[step.output] = {std::move(out)};
            break;
        }

        case PhysicalOp::kProject:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_project(*input)};
            break;
        }

        case PhysicalOp::kCount:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_bool_column(*input, "COUNT", error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_count(*input)};
            break;
        }

        case PhysicalOp::kCountSecret:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_bool_column(*input, "COUNT", error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_count_secret(*input)};
            break;
        }

        case PhysicalOp::kCountStar:
            values[step.output] = {step.static_value};
            break;

        case PhysicalOp::kSum:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {secure_sum_collective(*input)};
            break;
        }

        case PhysicalOp::kSumSecret:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_sum_secret(*input)};
            break;
        }

        case PhysicalOp::kMaskedSum:
        {
            const SecColumn* mask = nullptr;
            const SecColumn* col = nullptr;
            if (!require_column_value(values, step.input, mask, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, col, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {secure_masked_sum_collective(*mask, *col, error)};
            if (!error.empty())
            {
                return make_error_result("EXEC_ERROR", error);
            }
            break;
        }

        case PhysicalOp::kMaskedSumSecret:
        {
            const SecColumn* mask = nullptr;
            const SecColumn* col = nullptr;
            if (!require_column_value(values, step.input, mask, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, col, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_masked_sum_secret(*mask, *col)};
            break;
        }

        case PhysicalOp::kRevealScalar:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_reveal_scalar(*input)};
            break;
        }

        case PhysicalOp::kMaterializedJoinEq:
        {
            const SecColumn* left_key = nullptr;
            const SecColumn* right_key = nullptr;
            if (!require_column_value(values, step.left_key_input,
                                      left_key, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.right_key_input,
                                      right_key, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_left_validity;
            empty_left_validity.domain = ShareDomain::kBool;
            empty_left_validity.bit_width = 1;
            empty_left_validity.row_count = 0;
            const SecColumn* left_validity = &empty_left_validity;
            if (!step.left_validity_input.empty()
                && !require_column_value(values, step.left_validity_input,
                                         left_validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_right_validity;
            empty_right_validity.domain = ShareDomain::kBool;
            empty_right_validity.bit_width = 1;
            empty_right_validity.row_count = 0;
            const SecColumn* right_validity = &empty_right_validity;
            if (!step.right_validity_input.empty()
                && !require_column_value(values, step.right_validity_input,
                                         right_validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            if (step.left_payload_inputs.size()
                != step.left_payload_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kMaterializedJoinEq: left payload input/output size mismatch");
            }
            if (step.right_payload_inputs.size()
                != step.right_payload_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kMaterializedJoinEq: right payload input/output size mismatch");
            }

            std::vector<SecColumn> left_payloads;
            left_payloads.reserve(step.left_payload_inputs.size());
            for (const auto& name : step.left_payload_inputs)
            {
                const SecColumn* payload = nullptr;
                if (!require_column_value(values, name, payload, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                left_payloads.push_back(*payload);
            }

            std::vector<SecColumn> right_payloads;
            right_payloads.reserve(step.right_payload_inputs.size());
            for (const auto& name : step.right_payload_inputs)
            {
                const SecColumn* payload = nullptr;
                if (!require_column_value(values, name, payload, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                right_payloads.push_back(*payload);
            }

            auto joined = sec_materialized_join_eq(
                *left_validity, *left_key, *right_validity, *right_key,
                left_payloads, right_payloads);
            if (joined.left_payloads.size() != step.left_payload_outputs.size()
                || joined.right_payloads.size()
                    != step.right_payload_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kMaterializedJoinEq: operator returned payload count mismatch");
            }
            if (joined.validity.row_count != step.join_row_bound)
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kMaterializedJoinEq: runtime row count does not match public bound");
            }

            values[step.output] = {std::move(joined.validity)};
            for (size_t i = 0; i < joined.left_payloads.size(); ++i)
            {
                values[step.left_payload_outputs[i]] = {
                    std::move(joined.left_payloads[i])};
            }
            for (size_t i = 0; i < joined.right_payloads.size(); ++i)
            {
                values[step.right_payload_outputs[i]] = {
                    std::move(joined.right_payloads[i])};
            }
            break;
        }

        case PhysicalOp::kOrqJoinAgg:
        {
            const SecColumn* left_key = nullptr;
            const SecColumn* right_key = nullptr;
            if (!require_column_value(values, step.left_key_input,
                                      left_key, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.right_key_input,
                                      right_key, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_left_validity;
            empty_left_validity.domain = ShareDomain::kBool;
            empty_left_validity.bit_width = 1;
            empty_left_validity.row_count = 0;
            const SecColumn* left_validity = &empty_left_validity;
            if (!step.left_validity_input.empty()
                && !require_column_value(values, step.left_validity_input,
                                         left_validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_right_validity;
            empty_right_validity.domain = ShareDomain::kBool;
            empty_right_validity.bit_width = 1;
            empty_right_validity.row_count = 0;
            const SecColumn* right_validity = &empty_right_validity;
            if (!step.right_validity_input.empty()
                && !require_column_value(values, step.right_validity_input,
                                         right_validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            if (step.orq_left_payload_inputs.size()
                != step.orq_left_payload_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kOrqJoinAgg: left payload input/output size mismatch");
            }
            if (step.orq_aggregate_kinds.size()
                != step.orq_aggregate_inputs.size()
                || step.orq_aggregate_kinds.size()
                   != step.orq_aggregate_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kOrqJoinAgg: aggregate kind/input/output size mismatch");
            }

            std::vector<SecColumn> left_payloads;
            left_payloads.reserve(step.orq_left_payload_inputs.size());
            for (const auto& name : step.orq_left_payload_inputs)
            {
                const SecColumn* payload = nullptr;
                if (!require_column_value(values, name, payload, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                left_payloads.push_back(*payload);
            }

            std::vector<OrqAggregationSpec> specs;
            specs.reserve(step.orq_aggregate_kinds.size());
            for (size_t i = 0; i < step.orq_aggregate_kinds.size(); ++i)
            {
                OrqAggregationSpec spec;
                spec.output_name = step.orq_aggregate_outputs[i];
                if (step.orq_aggregate_kinds[i] == PhysicalAggregateKind::kCount)
                {
                    spec.kind = OrqAggregateKind::kCount;
                }
                else
                {
                    spec.kind = OrqAggregateKind::kSum;
                    const SecColumn* input = nullptr;
                    if (!require_column_value(values,
                                              step.orq_aggregate_inputs[i],
                                              input, error))
                    {
                        return make_error_result("EXEC_ERROR", error);
                    }
                    spec.input = *input;
                }
                specs.push_back(std::move(spec));
            }

            auto joined = sec_orq_join_agg(
                *left_key, *left_validity, *right_key, *right_validity,
                left_payloads, specs);
            if (joined.left_payloads.size()
                    != step.orq_left_payload_outputs.size()
                || joined.aggregates.size()
                    != step.orq_aggregate_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kOrqJoinAgg: operator returned payload count mismatch");
            }

            values[step.output] = {std::move(joined.validity)};
            for (size_t i = 0; i < joined.left_payloads.size(); ++i)
            {
                values[step.orq_left_payload_outputs[i]] = {
                    std::move(joined.left_payloads[i])};
            }
            for (size_t i = 0; i < joined.aggregates.size(); ++i)
            {
                values[step.orq_aggregate_outputs[i]] = {
                    std::move(joined.aggregates[i])};
            }
            break;
        }

        case PhysicalOp::kOrqJoin:
        {
            if (step.orqjoin_left_key_inputs.size()
                    != step.orqjoin_right_key_inputs.size()
                || step.orqjoin_left_key_inputs.size()
                    != step.orqjoin_key_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR", "kOrqJoin: key arity mismatch");
            }
            if (step.orqjoin_left_payload_inputs.size()
                    != step.orqjoin_left_payload_outputs.size()
                || step.orqjoin_right_payload_inputs.size()
                    != step.orqjoin_right_payload_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR", "kOrqJoin: payload input/output size mismatch");
            }

            auto gather = [&](const std::vector<std::string>& names,
                              std::vector<SecColumn>& out) -> bool
            {
                out.reserve(names.size());
                for (const auto& name : names)
                {
                    const SecColumn* col = nullptr;
                    if (!require_column_value(values, name, col, error))
                    {
                        return false;
                    }
                    out.push_back(*col);
                }
                return true;
            };

            std::vector<SecColumn> left_keys;
            std::vector<SecColumn> right_keys;
            std::vector<SecColumn> left_payloads;
            std::vector<SecColumn> right_payloads;
            if (!gather(step.orqjoin_left_key_inputs, left_keys)
                || !gather(step.orqjoin_right_key_inputs, right_keys)
                || !gather(step.orqjoin_left_payload_inputs, left_payloads)
                || !gather(step.orqjoin_right_payload_inputs, right_payloads))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_left_validity;
            empty_left_validity.domain = ShareDomain::kBool;
            empty_left_validity.bit_width = 1;
            empty_left_validity.row_count = 0;
            const SecColumn* left_validity = &empty_left_validity;
            if (!step.orqjoin_left_validity_input.empty()
                && !require_column_value(values,
                                         step.orqjoin_left_validity_input,
                                         left_validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_right_validity;
            empty_right_validity.domain = ShareDomain::kBool;
            empty_right_validity.bit_width = 1;
            empty_right_validity.row_count = 0;
            const SecColumn* right_validity = &empty_right_validity;
            if (!step.orqjoin_right_validity_input.empty()
                && !require_column_value(values,
                                         step.orqjoin_right_validity_input,
                                         right_validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            OrqJoinType join_type = OrqJoinType::kInner;
            if (step.orqjoin_join_type == "semi")
            {
                join_type = OrqJoinType::kSemi;
            }
            else if (step.orqjoin_join_type == "anti")
            {
                join_type = OrqJoinType::kAnti;
            }
            else if (step.orqjoin_join_type == "left_outer")
            {
                join_type = OrqJoinType::kLeftOuter;
            }

            auto joined = sec_orq_join(left_keys, *left_validity, left_payloads,
                                       right_keys, *right_validity,
                                       right_payloads, join_type);

            const size_t expected =
                left_payloads.size() + left_keys.size() + right_payloads.size();
            if (joined.columns.size() != expected)
            {
                return make_error_result(
                    "EXEC_ERROR", "kOrqJoin: operator returned column count mismatch");
            }
            if (joined.validity.row_count != step.orqjoin_row_bound)
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kOrqJoin: runtime row count does not match public bound");
            }

            values[step.output] = {std::move(joined.validity)};
            size_t idx = 0;
            for (size_t i = 0; i < step.orqjoin_left_payload_outputs.size();
                 ++i, ++idx)
            {
                values[step.orqjoin_left_payload_outputs[i]] = {
                    std::move(joined.columns[idx])};
            }
            for (size_t i = 0; i < step.orqjoin_key_outputs.size(); ++i, ++idx)
            {
                values[step.orqjoin_key_outputs[i]] = {
                    std::move(joined.columns[idx])};
            }
            for (size_t i = 0; i < step.orqjoin_right_payload_outputs.size();
                 ++i, ++idx)
            {
                values[step.orqjoin_right_payload_outputs[i]] = {
                    std::move(joined.columns[idx])};
            }
            break;
        }

        case PhysicalOp::kOrqGroupAggregate:
        {
            if (step.orqgroup_key_inputs.size()
                    != step.orqgroup_key_outputs.size()
                || step.orqgroup_aggregate_kinds.size()
                    != step.orqgroup_aggregate_inputs.size()
                || step.orqgroup_aggregate_kinds.size()
                    != step.orqgroup_aggregate_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR", "kOrqGroupAggregate: key/agg size mismatch");
            }

            std::vector<SecColumn> group_keys;
            group_keys.reserve(step.orqgroup_key_inputs.size());
            for (const auto& name : step.orqgroup_key_inputs)
            {
                const SecColumn* col = nullptr;
                if (!require_column_value(values, name, col, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                group_keys.push_back(*col);
            }

            SecColumn empty_validity;
            empty_validity.domain = ShareDomain::kBool;
            empty_validity.bit_width = 1;
            empty_validity.row_count = 0;
            const SecColumn* validity = &empty_validity;
            if (!step.orqgroup_validity_input.empty()
                && !require_column_value(values, step.orqgroup_validity_input,
                                         validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            std::vector<OrqAggregationSpec> specs;
            specs.reserve(step.orqgroup_aggregate_kinds.size());
            for (size_t i = 0; i < step.orqgroup_aggregate_kinds.size(); ++i)
            {
                OrqAggregationSpec spec;
                spec.output_name = step.orqgroup_aggregate_outputs[i];
                const PhysicalAggregateKind pk = step.orqgroup_aggregate_kinds[i];
                if (pk == PhysicalAggregateKind::kCount)
                {
                    spec.kind = OrqAggregateKind::kCount;
                }
                else
                {
                    switch (pk)
                    {
                    case PhysicalAggregateKind::kSum:
                        spec.kind = OrqAggregateKind::kSum; break;
                    case PhysicalAggregateKind::kMin:
                        spec.kind = OrqAggregateKind::kMin; break;
                    case PhysicalAggregateKind::kMax:
                        spec.kind = OrqAggregateKind::kMax; break;
                    default:
                        spec.kind = OrqAggregateKind::kSum; break;
                    }
                    const SecColumn* input = nullptr;
                    if (!require_column_value(values,
                                              step.orqgroup_aggregate_inputs[i],
                                              input, error))
                    {
                        return make_error_result("EXEC_ERROR", error);
                    }
                    spec.input = *input;
                }
                specs.push_back(std::move(spec));
            }

            auto grouped = sec_orq_group_aggregate(
                group_keys, *validity, specs, step.orqgroup_input_presorted);
            if (grouped.group_keys.size() != step.orqgroup_key_outputs.size()
                || grouped.aggregates.size()
                    != step.orqgroup_aggregate_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kOrqGroupAggregate: operator returned column count mismatch");
            }

            values[step.output] = {std::move(grouped.validity)};
            for (size_t i = 0; i < grouped.group_keys.size(); ++i)
            {
                values[step.orqgroup_key_outputs[i]] = {
                    std::move(grouped.group_keys[i])};
            }
            for (size_t i = 0; i < grouped.aggregates.size(); ++i)
            {
                values[step.orqgroup_aggregate_outputs[i]] = {
                    std::move(grouped.aggregates[i])};
            }
            break;
        }

        case PhysicalOp::kOrqCountDistinct:
        {
            if (step.orqcd_key_inputs.size() != step.orqcd_key_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR", "kOrqCountDistinct: key size mismatch");
            }
            std::vector<SecColumn> group_keys;
            group_keys.reserve(step.orqcd_key_inputs.size());
            for (const auto& name : step.orqcd_key_inputs)
            {
                const SecColumn* col = nullptr;
                if (!require_column_value(values, name, col, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                group_keys.push_back(*col);
            }

            const SecColumn* distinct_col = nullptr;
            if (!require_column_value(values, step.orqcd_distinct_input,
                                      distinct_col, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            SecColumn empty_validity;
            empty_validity.domain = ShareDomain::kBool;
            empty_validity.bit_width = 1;
            empty_validity.row_count = 0;
            const SecColumn* validity = &empty_validity;
            if (!step.orqcd_validity_input.empty()
                && !require_column_value(values, step.orqcd_validity_input,
                                         validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }

            auto grouped = sec_orq_count_distinct(group_keys, *distinct_col,
                                                  *validity, step.orqcd_output);
            if (grouped.group_keys.size() != step.orqcd_key_outputs.size()
                || grouped.aggregates.size() != 1)
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kOrqCountDistinct: operator returned column count mismatch");
            }

            values[step.output] = {std::move(grouped.validity)};
            for (size_t i = 0; i < grouped.group_keys.size(); ++i)
            {
                values[step.orqcd_key_outputs[i]] = {
                    std::move(grouped.group_keys[i])};
            }
            values[step.orqcd_output] = {std::move(grouped.aggregates[0])};
            break;
        }

        case PhysicalOp::kMaskAnd:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_mask_and(*a, *b)};
            break;
        }

        case PhysicalOp::kBoolNot:
        {
            const SecColumn* input = nullptr;
            if (!require_column_value(values, step.input, input, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_bool_not(*input)};
            break;
        }

        case PhysicalOp::kAvgFinalize:
        {
            const SecColumn* sum_value = nullptr;
            const SecColumn* count_value = nullptr;
            if (!require_column_value(values, step.input, sum_value, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, count_value, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_avg_finalize(*sum_value, *count_value)};
            break;
        }

        case PhysicalOp::kArithAdd:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_add(*a, *b)};
            break;
        }

        case PhysicalOp::kArithSub:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_sub(*a, *b)};
            break;
        }

        case PhysicalOp::kArithMul:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_mul(*a, *b)};
            break;
        }

        case PhysicalOp::kArithEqual:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_equal(*a, *b)};
            break;
        }

        case PhysicalOp::kArithLess:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_less(*a, *b)};
            break;
        }

        case PhysicalOp::kBroadcastScalar:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_broadcast_scalar(*a, *b)};
            break;
        }

        case PhysicalOp::kArithToBoolMask:
        {
            const SecColumn* a = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_to_bool_mask(*a)};
            break;
        }

        case PhysicalOp::kArithDivConst:
        {
            const SecColumn* a = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_div_const(*a, step.static_value)};
            break;
        }

        case PhysicalOp::kArithDiv:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_arith_div(*a, *b)};
            break;
        }

        case PhysicalOp::kMaskOr:
        {
            const SecColumn* a = nullptr;
            const SecColumn* b = nullptr;
            if (!require_column_value(values, step.input, a, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            if (!require_column_value(values, step.input_b, b, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            values[step.output] = {sec_mask_or(*a, *b)};
            break;
        }

        case PhysicalOp::kIndexGather:
        {
            if (step.gather_columns.size() != step.gather_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kIndexGather: gather_columns / gather_outputs size mismatch");
            }
            auto cols = sec_index_gather(step.auxiliary_name,
                                         step.windows,
                                         step.table,
                                         step.gather_columns);
            if (cols.size() != step.gather_outputs.size())
            {
                return make_error_result(
                    "EXEC_ERROR",
                    "kIndexGather: sec_index_gather returned "
                    + std::to_string(cols.size()) + " columns, expected "
                    + std::to_string(step.gather_outputs.size()));
            }
            for (size_t i = 0; i < cols.size(); ++i)
            {
                values[step.gather_outputs[i]] = {std::move(cols[i])};
            }
            break;
        }

        case PhysicalOp::kOrqCompact:
        {
            const SecColumn* validity = nullptr;
            if (!require_column_value(values, step.orqcompact_validity_input,
                                      validity, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            std::vector<SecColumn> carries;
            carries.reserve(step.orqcompact_carry_inputs.size());
            for (const auto& name : step.orqcompact_carry_inputs)
            {
                const SecColumn* c = nullptr;
                if (!require_column_value(values, name, c, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                carries.push_back(*c);
            }
            // Compact valid rows to the public bound: every valid row
            // survives (the bound dominates the valid count by
            // construction), the rest are dummies the downstream join no
            // longer has to drag through its doubling broadcast. Rank-route
            // compaction (operators.h) does this in O(n) under quicksort
            // mode instead of a full flagged sort.
            const int64_t bound = std::min<int64_t>(step.orqcompact_limit,
                                                    validity->row_count);
            auto compacted = orq_compact_valid_rows(*validity, carries,
                                                    bound);
            values[step.output] = {std::move(compacted.validity)};
            for (size_t i = 0; i < step.orqcompact_carry_outputs.size(); ++i)
            {
                values[step.orqcompact_carry_outputs[i]] =
                    {std::move(compacted.payloads[i])};
            }
            break;
        }

        case PhysicalOp::kConcatBool:
        {
            std::vector<SecColumn> parts;
            parts.reserve(step.concat_inputs.size());
            for (const auto& name : step.concat_inputs)
            {
                const SecColumn* p = nullptr;
                if (!require_column_value(values, name, p, error))
                {
                    return make_error_result("EXEC_ERROR", error);
                }
                parts.push_back(*p);
            }
            values[step.output] = {sec_concat_bool(parts)};
            break;
        }
        }
    }
    return std::nullopt;
}

} // anonymous namespace

QueryResult execute_lowered_plan(const LoweredPlan& plan)
{
    std::unordered_map<std::string, RuntimeValue> values;
    values.reserve(plan.steps.size());

    if (auto early = run_steps(plan, values))
    {
        return *early;
    }

    QueryResult result;
    result.ok = true;

    if (plan.is_aggregate)
    {
        std::vector<ResultCell> row;
        row.reserve(plan.results.size());
        for (const auto& res : plan.results)
        {
            int64_t value = 0;
            std::string error;
            if (!require_scalar_value(values, res.step, value, error))
            {
                return make_error_result("EXEC_ERROR", error);
            }
            result.columns.push_back({res.alias, "int64"});
            row.push_back(value);
        }
        result.rows.push_back(std::move(row));
        return result;
    }

    std::vector<std::vector<int64_t>> reconstructed_columns;
    reconstructed_columns.reserve(plan.results.size());

    // Filtered projection: reconstruct the validity mask collectively so the
    // client can drop non-matching rows in plaintext. Empty for unfiltered
    // projections, where every row is emitted.
    std::vector<int64_t> validity;
    if (!plan.validity_step.empty())
    {
        const SecColumn* vcol = nullptr;
        std::string verr;
        if (!require_column_value(values, plan.validity_step, vcol, verr))
        {
            return make_error_result("EXEC_ERROR", verr);
        }
        validity = reconstruct_column_collective(*vcol);
    }

    int64_t row_count = -1;
    for (const auto& res : plan.results)
    {
        const SecColumn* column = nullptr;
        std::string error;
        if (!require_column_value(values, res.step, column, error))
        {
            return make_error_result("EXEC_ERROR", error);
        }

        auto plaintext = reconstruct_column_collective(*column);
        if (mpc_backend::is_client())
        {
            if (row_count < 0)
            {
                row_count = static_cast<int64_t>(plaintext.size());
            }
            else if (row_count != static_cast<int64_t>(plaintext.size()))
            {
                return make_error_result("EXEC_ERROR",
                                         "projected columns have mismatched row counts");
            }
        }

        result.columns.push_back({res.alias, "int64"});
        reconstructed_columns.push_back(std::move(plaintext));
    }

    if (mpc_backend::is_client())
    {
        const bool compact = !validity.empty();
        if (compact && static_cast<int64_t>(validity.size()) != row_count)
        {
            return make_error_result(
                "EXEC_ERROR",
                "validity mask length does not match projected row count");
        }
        result.rows.reserve(static_cast<size_t>(std::max<int64_t>(row_count, 0)));
        for (int64_t row_idx = 0; row_idx < row_count; ++row_idx)
        {
            // Client-side compaction: drop rows the predicate did not match.
            if (compact && validity[static_cast<size_t>(row_idx)] == 0)
            {
                continue;
            }
            std::vector<ResultCell> row;
            row.reserve(reconstructed_columns.size());
            for (const auto& column : reconstructed_columns)
            {
                row.push_back(column[static_cast<size_t>(row_idx)]);
            }
            result.rows.push_back(std::move(row));
        }
    }

    return result;
}

} // namespace privdex
