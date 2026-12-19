#include <AggregateFunctions/AggregateFunctionFactory.h>
#include <AggregateFunctions/AggregateFunctionSum.h>
#include <AggregateFunctions/IAggregateFunction.h>
#include <Columns/ColumnArray.h>
#include <Columns/ColumnsNumber.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypesNumber.h>
#include <IO/ReadHelpers.h>
#include <IO/WriteHelpers.h>
#include <Common/FieldVisitorConvertToNumber.h>
#include <Common/PODArray.h>
#include <Common/assert_cast.h>
#include <Common/typeid_cast.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace DB
{

namespace ErrorCodes
{
extern const int ARGUMENT_OUT_OF_BOUND;
extern const int BAD_ARGUMENTS;
extern const int ILLEGAL_TYPE_OF_ARGUMENT;
extern const int INCORRECT_DATA;
extern const int NUMBER_OF_ARGUMENTS_DOESNT_MATCH;
extern const int SIZES_OF_ARRAYS_DONT_MATCH;
}

struct Settings;

namespace
{

constexpr UInt64 MAX_FEATURES = std::numeric_limits<UInt16>::max();
constexpr size_t MAX_NEWTON_STEPS = 100;
constexpr Float64 NEWTON_TOLERANCE = 1e-9;

/// Row r has `lengths[r]` nonzero features: the next entries of `indices` and `values`.
/// The indices of a row increase strictly, so that each pair of its features
/// lands in the upper triangle of the Hessian.
struct RidgeLogisticRegressionData
{
    PaddedPODArray<UInt8> labels;
    PaddedPODArray<UInt16> lengths;
    PaddedPODArray<UInt16> indices;
    PaddedPODArray<Float64> values;

    void reserveForMore(size_t rows, size_t entries)
    {
        labels.reserve(labels.size() + rows);
        lengths.reserve(lengths.size() + rows);
        indices.reserve(indices.size() + entries);
        values.reserve(values.size() + entries);
    }
};

using Coefficients = PaddedPODArray<Float64>;

/// A plain sum over millions of rows has a rounding error larger than the loss decrease
/// of the last Newton steps, and the step-halving test then rejects steps that reduce the loss.
using LossSum = AggregateFunctionSumNeumaierData<Float64>;

class RidgeLogisticFit
{
public:
    RidgeLogisticFit(const RidgeLogisticRegressionData & data_, size_t size_, Float64 l2_)
        : data(data_)
        , size(size_)
        , l2(l2_)
        , gradient(size_)
        , hessian(size_ * size_)
        , step(size_)
        , candidate(size_)
    {
    }

    Coefficients fit()
    {
        const size_t rows = data.labels.size();
        const auto positive_count = std::count(data.labels.begin(), data.labels.end(), 1);
        const auto positives = static_cast<size_t>(positive_count);
        if (positives == 0 || positives == rows)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Aggregate function ridgeLogisticRegression requires rows with label 0 "
                "and rows with label 1, got {} rows with {} of label 1",
                rows,
                positives);

        Coefficients coefficients(size, 0.0);
        const Float64 rate = static_cast<Float64>(positives) / static_cast<Float64>(rows);
        coefficients[0] = std::log(rate / (1 - rate));

        for (size_t iteration = 0; iteration < MAX_NEWTON_STEPS; ++iteration)
        {
            const Float64 start = computeDerivatives(coefficients);
            solveNewtonStep();

            Float64 largest = largestAbsoluteStep();
            while (largest > NEWTON_TOLERANCE && lossAfterStep(coefficients) > start)
            {
                for (auto & value : step)
                    value /= 2;
                largest /= 2;
            }

            for (size_t i = 0; i < size; ++i)
                coefficients[i] -= step[i];

            if (largest <= NEWTON_TOLERANCE)
                return coefficients;
        }

        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "Aggregate function ridgeLogisticRegression did not converge in {} Newton steps",
            MAX_NEWTON_STEPS);
    }

private:
    const RidgeLogisticRegressionData & data;
    const size_t size;
    const Float64 l2;
    Coefficients gradient;
    PaddedPODArray<Float64> hessian;
    Coefficients step;
    Coefficients candidate;

    /// Returns the penalized loss at `coefficients`.
    Float64 computeDerivatives(const Coefficients & coefficients)
    {
        std::fill(gradient.begin(), gradient.end(), 0.0);
        std::fill(hessian.begin(), hessian.end(), 0.0);
        LossSum loss;

        forEachRow(
            coefficients,
            [&](UInt8 label,
                Float64 log_odds,
                const UInt16 * index,
                const Float64 * value,
                size_t length)
            {
                const Float64 risk = 1 / (1 + std::exp(-log_odds));
                const Float64 residual = risk - label;
                const Float64 weight = risk * (1 - risk);
                loss.add(rowLoss(label, log_odds));

                gradient[0] += residual;
                hessian[0] += weight;
                for (size_t a = 0; a < length; ++a)
                {
                    const Float64 weighted = weight * value[a];
                    gradient[index[a]] += residual * value[a];
                    hessian[index[a]] += weighted;
                    Float64 * hessian_row = &hessian[index[a] * size];
                    for (size_t b = a; b < length; ++b)
                        hessian_row[index[b]] += weighted * value[b];
                }
            });

        for (size_t i = 1; i < size; ++i)
        {
            gradient[i] += l2 * coefficients[i];
            hessian[i * size + i] += l2;
        }

        return loss.get() + penalty(coefficients);
    }

    /// Calls `visit(label, log_odds, indices, values, length)` for each row.
    template <typename Visit>
    void forEachRow(const Coefficients & coefficients, Visit && visit) const
    {
        const UInt16 * index = data.indices.data();
        const Float64 * value = data.values.data();
        for (size_t row = 0; row < data.labels.size(); ++row)
        {
            const size_t length = data.lengths[row];
            Float64 log_odds = coefficients[0];
            for (size_t a = 0; a < length; ++a)
                log_odds += coefficients[index[a]] * value[a];

            visit(data.labels[row], log_odds, index, value, length);
            index += length;
            value += length;
        }
    }

    static Float64 rowLoss(UInt8 label, Float64 log_odds)
    {
        const Float64 softplus = log_odds > 0 ? log_odds + std::log1p(std::exp(-log_odds))
                                              : std::log1p(std::exp(log_odds));
        return softplus - label * log_odds;
    }

    Float64 penalty(const Coefficients & coefficients) const
    {
        Float64 sum = 0;
        for (size_t i = 1; i < size; ++i)
            sum += l2 * coefficients[i] * coefficients[i];
        return 0.5 * sum;
    }

    /// Solves hessian * step = gradient.
    /// The Cholesky factor U of hessian = U^T U overwrites the upper triangle of hessian.
    void solveNewtonStep()
    {
        for (size_t i = 0; i < size; ++i)
        {
            Float64 * row = &hessian[i * size];
            for (size_t k = 0; k < i; ++k)
            {
                const Float64 * factor_row = &hessian[k * size];
                for (size_t j = i; j < size; ++j)
                    row[j] -= factor_row[i] * factor_row[j];
            }

            if (!(row[i] > 0))
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "The Hessian of aggregate function ridgeLogisticRegression "
                    "is not positive definite");

            const Float64 pivot = std::sqrt(row[i]);
            for (size_t j = i; j < size; ++j)
                row[j] /= pivot;
        }

        for (size_t i = 0; i < size; ++i)
        {
            Float64 sum = gradient[i];
            for (size_t k = 0; k < i; ++k)
                sum -= hessian[k * size + i] * step[k];
            step[i] = sum / hessian[i * size + i];
        }

        for (size_t i = size; i-- > 0;)
        {
            Float64 sum = step[i];
            for (size_t j = i + 1; j < size; ++j)
                sum -= hessian[i * size + j] * step[j];
            step[i] = sum / hessian[i * size + i];
        }
    }

    Float64 largestAbsoluteStep() const
    {
        Float64 largest = 0;
        for (auto value : step)
            largest = std::max(largest, std::abs(value));
        return largest;
    }

    Float64 lossAfterStep(const Coefficients & coefficients)
    {
        for (size_t i = 0; i < size; ++i)
            candidate[i] = coefficients[i] - step[i];

        LossSum loss;
        forEachRow(
            candidate,
            [&](UInt8 label, Float64 log_odds, const UInt16 *, const Float64 *, size_t)
            { loss.add(rowLoss(label, log_odds)); });

        return loss.get() + penalty(candidate);
    }
};

class AggregateFunctionRidgeLogisticRegression final
    : public IAggregateFunctionDataHelper<
          RidgeLogisticRegressionData,
          AggregateFunctionRidgeLogisticRegression>
{
public:
    AggregateFunctionRidgeLogisticRegression(
        const DataTypes & arguments, const Array & params, UInt64 features_, Float64 l2_)
        : IAggregateFunctionDataHelper<
              RidgeLogisticRegressionData,
              AggregateFunctionRidgeLogisticRegression>(arguments, params, createResultType())
        , features(features_)
        , l2(l2_)
    {
    }

    static DataTypePtr createResultType()
    {
        return std::make_shared<DataTypeArray>(std::make_shared<DataTypeFloat64>());
    }

    String getName() const override { return "ridgeLogisticRegression"; }

    bool allocatesMemoryInArena() const override { return false; }

    void add(AggregateDataPtr __restrict place, const IColumn ** columns, size_t row_num, Arena *)
        const override
    {
        const UInt8 label = assert_cast<const ColumnUInt8 &>(*columns[0]).getData()[row_num];
        const auto & index_array = assert_cast<const ColumnArray &>(*columns[1]);
        const auto & value_array = assert_cast<const ColumnArray &>(*columns[2]);
        const size_t index_offset = index_array.getOffsets()[row_num - 1];
        const size_t value_offset = value_array.getOffsets()[row_num - 1];
        const size_t length = index_array.getOffsets()[row_num] - index_offset;
        const size_t value_count = value_array.getOffsets()[row_num] - value_offset;
        if (length != value_count)
            throw Exception(
                ErrorCodes::SIZES_OF_ARRAYS_DONT_MATCH,
                "Aggregate function {} got {} indices and {} values in one row",
                getName(),
                length,
                value_count);

        if (label > 1)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Aggregate function {} requires a label of 0 or 1, got {}",
                getName(),
                UInt32{label});

        const IColumn & indices = index_array.getData();
        const IColumn & value_column = value_array.getData();
        const auto & values = assert_cast<const ColumnFloat64 &>(value_column).getData();
        UInt64 previous = 0;
        for (size_t i = 0; i < length; ++i)
        {
            const UInt64 index = indices.getUInt(index_offset + i);
            const Float64 value = values[value_offset + i];
            if (!isValidFeature(previous, index, value))
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Aggregate function {} requires strictly increasing indices from 1 to {} "
                    "and finite values, got index {} after index {} with value {}",
                    getName(),
                    features,
                    index,
                    previous,
                    value);
            previous = index;
        }

        auto & state = data(place);
        state.reserveForMore(1, length);
        state.labels.push_back(label);
        state.lengths.push_back(static_cast<UInt16>(length));
        for (size_t i = 0; i < length; ++i)
            state.indices.push_back(static_cast<UInt16>(indices.getUInt(index_offset + i)));
        state.values.insert(values.begin() + value_offset, values.begin() + value_offset + length);
    }

    void mergeImpl(
        AggregateDataPtr __restrict place,
        ConstAggregateDataPtr rhs,
        Arena *) const override
    {
        auto & state = data(place);
        const auto & other = data(rhs);
        state.reserveForMore(other.labels.size(), other.indices.size());
        state.labels.insert(other.labels.begin(), other.labels.end());
        state.lengths.insert(other.lengths.begin(), other.lengths.end());
        state.indices.insert(other.indices.begin(), other.indices.end());
        state.values.insert(other.values.begin(), other.values.end());
    }

    void serialize(
        ConstAggregateDataPtr __restrict place,
        WriteBuffer & buf,
        std::optional<size_t>) const override
    {
        const auto & state = data(place);
        writeVarUInt(state.labels.size(), buf);
        for (auto label : state.labels)
            writeBinary(label, buf);
        for (auto length : state.lengths)
            writeBinaryLittleEndian(length, buf);
        for (auto index : state.indices)
            writeBinaryLittleEndian(index, buf);
        for (auto value : state.values)
            writeBinaryLittleEndian(value, buf);
    }

    void deserialize(
        AggregateDataPtr __restrict place,
        ReadBuffer & buf,
        std::optional<size_t>,
        Arena *) const override
    {
        auto & state = data(place);
        size_t rows = 0;
        readVarUInt(rows, buf);

        for (size_t row = 0; row < rows; ++row)
        {
            UInt8 label = 0;
            readBinary(label, buf);
            if (label > 1)
                throw Exception(
                    ErrorCodes::INCORRECT_DATA,
                    "The state of aggregate function {} has a label of {}",
                    getName(),
                    UInt32{label});
            state.labels.push_back(label);
        }

        size_t entries = 0;
        for (size_t row = 0; row < rows; ++row)
        {
            UInt16 length = 0;
            readBinaryLittleEndian(length, buf);
            state.lengths.push_back(length);
            entries += length;
        }

        for (size_t entry = 0; entry < entries; ++entry)
        {
            UInt16 index = 0;
            readBinaryLittleEndian(index, buf);
            state.indices.push_back(index);
        }

        for (size_t entry = 0; entry < entries; ++entry)
        {
            Float64 value = 0;
            readBinaryLittleEndian(value, buf);
            state.values.push_back(value);
        }

        size_t entry = 0;
        for (auto length : state.lengths)
        {
            UInt64 previous = 0;
            for (size_t i = 0; i < length; ++i, ++entry)
            {
                if (!isValidFeature(previous, state.indices[entry], state.values[entry]))
                    throw Exception(
                        ErrorCodes::INCORRECT_DATA,
                        "The state of aggregate function {} has an invalid feature",
                        getName());
                previous = state.indices[entry];
            }
        }
    }

    void insertResultInto(AggregateDataPtr __restrict place, IColumn & to, Arena *) const override
    {
        RidgeLogisticFit model(data(place), features + 1, l2);
        const Coefficients coefficients = model.fit();
        auto & result = assert_cast<ColumnArray &>(to);
        auto & result_column = result.getData();
        auto & result_values = assert_cast<ColumnFloat64 &>(result_column).getData();
        result_values.insert(coefficients.begin(), coefficients.end());
        result.getOffsets().push_back(result_values.size());
    }

private:
    const UInt64 features;
    const Float64 l2;

    bool isValidFeature(UInt64 previous, UInt64 index, Float64 value) const
    {
        return previous < index && index <= features && std::isfinite(value);
    }
};

AggregateFunctionPtr createAggregateFunctionRidgeLogisticRegression(
    const std::string & name,
    const DataTypes & argument_types,
    const Array & parameters,
    const Settings *)
{
    if (parameters.size() != 2)
        throw Exception(
            ErrorCodes::NUMBER_OF_ARGUMENTS_DOESNT_MATCH,
            "Aggregate function {} requires two parameters: "
            "the number of features and the L2 penalty",
            name);

    if (parameters[0].getType() != Field::Types::UInt64)
        throw Exception(
            ErrorCodes::ILLEGAL_TYPE_OF_ARGUMENT,
            "The number of features of aggregate function {} must be an unsigned integer",
            name);

    const UInt64 features = parameters[0].safeGet<UInt64>();
    if (features == 0 || features > MAX_FEATURES)
        throw Exception(
            ErrorCodes::ARGUMENT_OUT_OF_BOUND,
            "The number of features of aggregate function {} must be from 1 to {}, got {}",
            name,
            MAX_FEATURES,
            features);

    const Float64 l2 = applyVisitor(FieldVisitorConvertToNumber<Float64>(), parameters[1]);
    if (!(l2 > 0) || !std::isfinite(l2))
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "The L2 penalty of aggregate function {} must be positive and finite, got {}",
            name,
            l2);

    if (argument_types.size() != 3)
        throw Exception(
            ErrorCodes::NUMBER_OF_ARGUMENTS_DOESNT_MATCH,
            "Aggregate function {} requires three arguments: "
            "the label, the feature indices and the feature values",
            name);

    const auto * indices = typeid_cast<const DataTypeArray *>(argument_types[1].get());
    const auto * values = typeid_cast<const DataTypeArray *>(argument_types[2].get());
    const bool is_label_valid = WhichDataType(argument_types[0]).isUInt8();
    const bool are_indices_valid
        = indices && WhichDataType(indices->getNestedType()).isNativeUInt();
    const bool are_values_valid = values && WhichDataType(values->getNestedType()).isFloat64();
    if (!is_label_valid || !are_indices_valid || !are_values_valid)
        throw Exception(
            ErrorCodes::ILLEGAL_TYPE_OF_ARGUMENT,
            "Aggregate function {} requires arguments of types UInt8 or Bool, "
            "Array(UInt8|UInt16|UInt32|UInt64) and Array(Float64), got {}, {} and {}",
            name,
            argument_types[0]->getName(),
            argument_types[1]->getName(),
            argument_types[2]->getName());

    return std::make_shared<AggregateFunctionRidgeLogisticRegression>(
        argument_types, parameters, features, l2);
}

}

void registerAggregateFunctionRidgeLogisticRegression(AggregateFunctionFactory & factory);
void registerAggregateFunctionRidgeLogisticRegression(AggregateFunctionFactory & factory)
{
    FunctionDocumentation::Description description = R"(
Fits a logistic regression model with an L2 (ridge) penalty by Newton's method,
and returns its coefficients.

The function minimizes `sum(log(1 + exp(z)) - y * z) + l2 / 2 * sum(b[j]^2)`,
where `z = b[0] + sum(b[j] * x[j])` for each row.
The penalty excludes the intercept `b[0]`.

The fit starts with `b[0] = log(p / (1 - p))`, where `p` is the share of rows with label 1,
and with zero for the other coefficients.
Each Newton step solves the Newton system by a Cholesky factorization.
The step halves while the penalized loss increases
and the step changes a coefficient by more than `1e-9`.
The fit ends after the first applied step that changes no coefficient by more than `1e-9`.
If 100 steps do not reach this tolerance, the function throws an exception.

Each row lists only its nonzero features, as indices from 1 to `features` and their values.
The state keeps all rows: at least 3 bytes for each row and 10 bytes for each nonzero feature.
The function fits the model when it finalizes the state.
The fit uses one thread and a dense Hessian of `(features + 1)^2` values of type `Float64`.
Each Newton step reads all rows at least twice.
    )";
    FunctionDocumentation::Syntax syntax = R"(
ridgeLogisticRegression(features, l2)(label, indices, values)
    )";
    FunctionDocumentation::Arguments arguments = {
        {"label", "The outcome of the row: 0 or 1.", {"UInt8", "Bool"}},
        {"indices",
            "The indices of the nonzero features of the row. "
            "They must increase strictly and be from 1 to `features`.",
            {"Array(UInt8)", "Array(UInt16)", "Array(UInt32)", "Array(UInt64)"}},
        {"values",
            "The values of the features in `indices`. They must be finite.",
            {"Array(Float64)"}},
    };
    FunctionDocumentation::Parameters parameters = {
        {"features", "The number of features, from 1 to 65535.", {"UInt64"}},
        {"l2", "The L2 penalty. It must be positive.", {"Float64"}},
    };
    FunctionDocumentation::ReturnedValue returned_value = {
        "`features + 1` coefficients. "
        "Element 1 is the intercept. Element `i + 1` is the coefficient of feature `i`.",
        {"Array(Float64)"}};
    FunctionDocumentation::Examples examples = {
    {
        "Fit a model",
        R"(
SELECT ridgeLogisticRegression(2, 1.0)(label, indices, values) AS coefficients
FROM values('label UInt8, indices Array(UInt8), values Array(Float64)',
    (0, [], []),
    (0, [1], [1.]),
    (1, [1], [1.]),
    (1, [1, 2], [1., 2.]),
    (0, [2], [1.]),
    (1, [1, 2], [1., 1.]))
        )",
        R"(
┌─coefficients───────────────────────────────────────────────┐
│ [-0.8332871253804494,0.7273746897109583,0.528649686474193] │
└────────────────────────────────────────────────────────────┘
        )"
    }
    };
    FunctionDocumentation::IntroducedIn introduced_in = {26, 10};
    FunctionDocumentation::Category category = FunctionDocumentation::Category::AggregateFunction;
    FunctionDocumentation documentation = {
        description,
        syntax,
        arguments,
        parameters,
        returned_value,
        examples,
        introduced_in,
        category};

    factory.registerFunction(
        "ridgeLogisticRegression",
        {createAggregateFunctionRidgeLogisticRegression, documentation});
}

}
