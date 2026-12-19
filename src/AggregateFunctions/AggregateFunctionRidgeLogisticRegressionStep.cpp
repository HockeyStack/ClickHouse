#include <AggregateFunctions/AggregateFunctionFactory.h>
#include <AggregateFunctions/AggregateFunctionSum.h>
#include <AggregateFunctions/IAggregateFunction.h>
#include <Columns/ColumnArray.h>
#include <Columns/ColumnTuple.h>
#include <Columns/ColumnsNumber.h>
#include <Common/FieldVisitorConvertToNumber.h>
#include <Common/VectorWithMemoryTracking.h>
#include <Common/assert_cast.h>
#include <Common/typeid_cast.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeFactory.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypesNumber.h>
#include <IO/ReadHelpers.h>
#include <IO/WriteHelpers.h>

#include <fmt/ranges.h>

#include <algorithm>
#include <cmath>

namespace DB
{

namespace ErrorCodes
{
extern const int ARGUMENT_OUT_OF_BOUND;
extern const int BAD_ARGUMENTS;
extern const int ILLEGAL_TYPE_OF_ARGUMENT;
extern const int NUMBER_OF_ARGUMENTS_DOESNT_MATCH;
extern const int SIZES_OF_ARRAYS_DONT_MATCH;
}

struct Settings;

namespace
{

constexpr auto NAME = "ridgeLogisticRegressionStep";
constexpr UInt64 MAX_FEATURES = 4096;
constexpr UInt32 MAX_NEWTON_STEPS = 100;
constexpr Float64 NEWTON_TOLERANCE = 1e-9;

using Floats = VectorWithMemoryTracking<Float64>;

/// The optimizer state between two passes.
/// The next pass reads the rows at the point `coefficients - step`.
struct Model
{
    Floats coefficients;
    Floats step;
    /// The penalized loss at the last accepted point.
    Float64 loss = 0;
    /// The number of Newton steps that `coefficients` include.
    UInt32 iteration = 0;
    bool converged = false;

    bool operator==(const Model &) const = default;
};

DataTypePtr createModelType()
{
    auto floats = std::make_shared<DataTypeArray>(std::make_shared<DataTypeFloat64>());
    DataTypes types{
        floats,
        floats,
        std::make_shared<DataTypeFloat64>(),
        std::make_shared<DataTypeUInt32>(),
        DataTypeFactory::instance().get("Bool")};
    Strings names{"coefficients", "step", "loss", "iteration", "converged"};
    return std::make_shared<DataTypeTuple>(std::move(types), std::move(names));
}

void insertFloats(IColumn & to, const Floats & values)
{
    auto & array = assert_cast<ColumnArray &>(to);
    auto & data = assert_cast<ColumnFloat64 &>(array.getData()).getData();
    data.insert(values.begin(), values.end());
    array.getOffsets().push_back(data.size());
}

void insertModel(IColumn & to, const Model & model)
{
    auto & tuple = assert_cast<ColumnTuple &>(to);
    insertFloats(tuple.getColumn(0), model.coefficients);
    insertFloats(tuple.getColumn(1), model.step);
    assert_cast<ColumnFloat64 &>(tuple.getColumn(2)).getData().push_back(model.loss);
    assert_cast<ColumnUInt32 &>(tuple.getColumn(3)).getData().push_back(model.iteration);
    assert_cast<ColumnUInt8 &>(tuple.getColumn(4)).getData().push_back(model.converged);
}

Floats toFloats(const Field & field)
{
    Floats values;
    for (const auto & value : field.safeGet<Array>())
        values.push_back(value.safeGet<Float64>());
    return values;
}

Model readModel(const IColumn & column, size_t row)
{
    const Tuple fields = column[row].safeGet<Tuple>();
    Model model;
    model.coefficients = toFloats(fields[0]);
    model.step = toFloats(fields[1]);
    model.loss = fields[2].safeGet<Float64>();
    model.iteration = static_cast<UInt32>(fields[3].safeGet<UInt64>());
    model.converged = fields[4].safeGet<bool>();
    return model;
}

/// The loss, the gradient and the Hessian of the rows at `point`, without the penalty.
struct StepData
{
    Model model;
    /// `model.coefficients - model.step`
    Floats point;
    Floats gradient;
    /// The upper triangle in row-major order.
    Floats hessian;
    /// A plain sum over millions of rows has a rounding error larger than the loss decrease
    /// of the last Newton steps, and the fit then rejects steps that reduce the loss.
    AggregateFunctionSumNeumaierData<Float64> loss;
    UInt64 rows = 0;
};

/// Runs one pass of Newton's method with step halving, and returns the model for the next pass.
/// Without a model argument, the pass is the first one. It reads the rows at the start point:
/// the log odds of the label as the intercept, and zero for the other coefficients.
class AggregateFunctionRidgeLogisticRegressionStep final
    : public IAggregateFunctionDataHelper<StepData, AggregateFunctionRidgeLogisticRegressionStep>
{
public:
    AggregateFunctionRidgeLogisticRegressionStep(
        const DataTypes & arguments, const Array & params, size_t size_, Float64 l2_)
        : IAggregateFunctionDataHelper(arguments, params, createModelType())
        , size(size_)
        , l2(l2_)
        , has_model(arguments.size() == 4)
        , index_type(getIndexType(*arguments[arguments.size() - 2]))
    {
    }

    String getName() const override { return NAME; }

    bool allocatesMemoryInArena() const override { return false; }

    void add(AggregateDataPtr __restrict place, const IColumn ** columns, size_t row_num, Arena *)
        const override
    {
        auto & state = data(place);
        if (state.rows == 0)
        {
            setModel(state, has_model ? readModel(*columns[0], row_num) : startModel());
        }

        const IColumn ** row_columns = columns + has_model;
        const UInt8 label = assert_cast<const ColumnUInt8 &>(*row_columns[0]).getData()[row_num];
        if (label > 1)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Aggregate function {} requires a label of 0 or 1, got {}",
                NAME,
                UInt32{label});

        const auto & indices = assert_cast<const ColumnArray &>(*row_columns[1]);
        const auto & values = assert_cast<const ColumnArray &>(*row_columns[2]);
        switch (index_type)
        {
            case TypeIndex::UInt8:
                return addRow<UInt8>(state, label, indices, values, row_num);
            case TypeIndex::UInt16:
                return addRow<UInt16>(state, label, indices, values, row_num);
            case TypeIndex::UInt32:
                return addRow<UInt32>(state, label, indices, values, row_num);
            default:
                return addRow<UInt64>(state, label, indices, values, row_num);
        }
    }

    void mergeImpl(
        AggregateDataPtr __restrict place,
        ConstAggregateDataPtr rhs,
        Arena *) const override
    {
        auto & state = data(place);
        const auto & other = data(rhs);
        if (other.rows == 0)
            return;

        if (state.rows == 0)
        {
            state = other;
            return;
        }

        if (state.model != other.model)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Aggregate function {} requires one model for all rows of a group",
                NAME);

        for (size_t i = 0; i < state.gradient.size(); ++i)
            state.gradient[i] += other.gradient[i];
        for (size_t i = 0; i < state.hessian.size(); ++i)
            state.hessian[i] += other.hessian[i];
        state.loss.merge(other.loss);
        state.rows += other.rows;
    }

    void serialize(
        ConstAggregateDataPtr __restrict place,
        WriteBuffer & buf,
        std::optional<size_t>) const override
    {
        const auto & state = data(place);
        writeVarUInt(state.rows, buf);
        if (state.rows == 0)
            return;

        writeFloats(state.model.coefficients, buf);
        writeFloats(state.model.step, buf);
        writeBinaryLittleEndian(state.model.loss, buf);
        writeBinaryLittleEndian(state.model.iteration, buf);
        writeFloats(state.gradient, buf);
        writeFloats(state.hessian, buf);
        state.loss.write(buf);
    }

    void deserialize(
        AggregateDataPtr __restrict place,
        ReadBuffer & buf,
        std::optional<size_t>,
        Arena *) const override
    {
        auto & state = data(place);
        UInt64 rows = 0;
        readVarUInt(rows, buf);
        if (rows == 0)
            return;

        Model model = startModel();
        readFloats(model.coefficients, buf);
        readFloats(model.step, buf);
        readBinaryLittleEndian(model.loss, buf);
        readBinaryLittleEndian(model.iteration, buf);
        setModel(state, std::move(model));
        readFloats(state.gradient, buf);
        readFloats(state.hessian, buf);
        state.loss.read(buf);
        state.rows = rows;
    }

    void insertResultInto(AggregateDataPtr __restrict place, IColumn & to, Arena *) const override
    {
        const auto & state = data(place);
        if (state.rows == 0)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS, "Aggregate function {} got no rows", NAME);

        Floats point = state.point;
        Floats gradient = state.gradient;
        Floats hessian = state.hessian;
        Float64 loss = state.loss.get();
        if (!has_model)
        {
            loss = moveToStartPoint(static_cast<Float64>(state.rows), point, gradient, hessian);
        }

        loss += penalty(point);
        if (!std::isfinite(loss))
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "The loss of aggregate function {} is not finite",
                NAME);

        Model next = state.model;
        if (has_model && loss > state.model.loss)
        {
            for (auto & value : next.step)
                value /= 2;
        }
        else
        {
            if (has_model)
            {
                ++next.iteration;
            }

            if (next.iteration == MAX_NEWTON_STEPS)
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Aggregate function {} did not converge in {} Newton steps",
                    NAME,
                    MAX_NEWTON_STEPS);

            next.step = newtonStep(point, std::move(gradient), std::move(hessian));
            next.coefficients = std::move(point);
            next.loss = loss;
        }

        Float64 largest = 0;
        for (auto value : next.step)
            largest = std::max(largest, std::abs(value));

        if (largest <= NEWTON_TOLERANCE)
        {
            for (size_t i = 0; i < size; ++i)
                next.coefficients[i] -= next.step[i];
            next.step.clear();
            ++next.iteration;
            next.converged = true;
        }
        insertModel(to, next);
    }

private:
    /// The number of coefficients: the intercept and one for each feature.
    const size_t size;
    const Float64 l2;
    const bool has_model;
    const TypeIndex index_type;

    static TypeIndex getIndexType(const IDataType & indices)
    {
        return assert_cast<const DataTypeArray &>(indices).getNestedType()->getTypeId();
    }

    /// A placeholder for the first pass: its point is not known before the pass ends.
    Model startModel() const
    {
        Model model;
        model.coefficients.assign(size, 0.0);
        model.step.assign(size, 0.0);
        return model;
    }

    void setModel(StepData & state, Model && model) const
    {
        if (model.coefficients.size() != size || model.step.size() != size || model.converged)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Aggregate function {} with {} features requires a model that has not converged, "
                "with {} coefficients and a step of {} values, got {} and {}",
                NAME,
                size - 1,
                size,
                size,
                model.coefficients.size(),
                model.step.size());

        state.point = model.coefficients;
        for (size_t i = 0; i < size; ++i)
            state.point[i] -= model.step[i];
        state.gradient.assign(size, 0.0);
        state.hessian.assign(size * (size + 1) / 2, 0.0);
        state.model = std::move(model);
    }

    template <typename Index>
    void addRow(
        StepData & state,
        UInt8 label,
        const ColumnArray & indices,
        const ColumnArray & values,
        size_t row_num) const
    {
        const size_t index_offset = indices.getOffsets()[row_num - 1];
        const size_t value_offset = values.getOffsets()[row_num - 1];
        const size_t length = indices.getOffsets()[row_num] - index_offset;
        const size_t value_count = values.getOffsets()[row_num] - value_offset;
        if (length != value_count)
            throw Exception(
                ErrorCodes::SIZES_OF_ARRAYS_DONT_MATCH,
                "Aggregate function {} got {} indices and {} values in one row",
                NAME,
                length,
                value_count);

        const auto & index_data = assert_cast<const ColumnVector<Index> &>(indices.getData());
        const auto & value_data = assert_cast<const ColumnFloat64 &>(values.getData());
        const Index * index = index_data.getData().data() + index_offset;
        const Float64 * value = value_data.getData().data() + value_offset;

        UInt64 previous = 0;
        Float64 log_odds = state.point[0];
        for (size_t a = 0; a < length; ++a)
        {
            if (index[a] <= previous || index[a] >= size || !std::isfinite(value[a]))
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "Aggregate function {} requires strictly increasing indices from 1 to {} "
                    "and finite values, got index {} after index {} with value {}",
                    NAME,
                    size - 1,
                    UInt64{index[a]},
                    previous,
                    value[a]);
            previous = index[a];
            log_odds += state.point[index[a]] * value[a];
        }

        /// The first pass adds unscaled sums: see `moveToStartPoint`.
        Float64 residual = -static_cast<Float64>(label);
        Float64 weight = 1;
        if (has_model)
        {
            const Float64 tail = std::exp(-std::abs(log_odds));
            const Float64 risk = log_odds >= 0 ? 1 / (1 + tail) : tail / (1 + tail);
            residual = risk - label;
            weight = risk * (1 - risk);
            state.loss.add(std::max(log_odds, 0.0) + std::log1p(tail) - label * log_odds);
        }

        Float64 * gradient = state.gradient.data();
        Float64 * intercept_row = state.hessian.data();
        gradient[0] += residual;
        intercept_row[0] += weight;
        for (size_t a = 0; a < length; ++a)
        {
            const Float64 weighted = weight * value[a];
            gradient[index[a]] += residual * value[a];
            intercept_row[index[a]] += weighted;
            Float64 * row = hessianRow(state.hessian, index[a]);
            for (size_t b = a; b < length; ++b)
                row[index[b]] += weighted * value[b];
        }
        ++state.rows;
    }

    /// Returns a pointer such that element `j >= i` of row `i` is at `[j]`.
    template <typename Hessian>
    auto hessianRow(Hessian & hessian, size_t i) const
    {
        return hessian.data() + i * size - i * (i + 1) / 2;
    }

    /// At the start point, each row has the same risk: the share of rows with label 1.
    /// The first pass does not know the share. It adds each row with a residual of `-label`
    /// and a weight of 1, and this function scales the sums. Returns the loss at the start point.
    Float64 moveToStartPoint(
        Float64 rows, Floats & point, Floats & gradient, Floats & hessian) const
    {
        const Float64 positives = -gradient[0];
        if (positives == 0 || positives == rows)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "Aggregate function {} requires rows with label 0 and rows with label 1, "
                "got {} rows with {} of label 1",
                NAME,
                rows,
                positives);

        const Float64 risk = positives / rows;
        point[0] = std::log(risk / (1 - risk));
        /// Row 0 of the unscaled Hessian holds the sum of each feature.
        for (size_t i = 0; i < size; ++i)
            gradient[i] += risk * hessian[i];
        for (auto & value : hessian)
            value *= risk * (1 - risk);
        return -rows * std::log1p(-risk) - positives * point[0];
    }

    Float64 penalty(const Floats & coefficients) const
    {
        Float64 sum = 0;
        for (size_t i = 1; i < size; ++i)
            sum += l2 * coefficients[i] * coefficients[i];
        return 0.5 * sum;
    }

    /// Solves (hessian + penalty) * step = gradient + penalty by a Cholesky factorization.
    /// `step` holds the gradient and `factor` holds the Hessian, both without the penalty.
    Floats newtonStep(const Floats & point, Floats step, Floats factor) const
    {
        for (size_t i = 1; i < size; ++i)
        {
            step[i] += l2 * point[i];
            hessianRow(factor, i)[i] += l2;
        }

        for (size_t i = 0; i < size; ++i)
        {
            Float64 * row = hessianRow(factor, i);
            for (size_t k = 0; k < i; ++k)
            {
                const Float64 * upper_row = hessianRow(factor, k);
                const Float64 multiplier = upper_row[i];
                for (size_t j = i; j < size; ++j)
                    row[j] -= multiplier * upper_row[j];
            }

            if (!(row[i] > 0))
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "The Hessian of aggregate function {} is not positive definite",
                    NAME);

            const Float64 pivot = std::sqrt(row[i]);
            for (size_t j = i; j < size; ++j)
                row[j] /= pivot;
        }

        for (size_t i = 0; i < size; ++i)
        {
            for (size_t k = 0; k < i; ++k)
                step[i] -= hessianRow(factor, k)[i] * step[k];
            step[i] /= hessianRow(factor, i)[i];
        }

        for (size_t i = size; i-- > 0;)
        {
            const Float64 * row = hessianRow(factor, i);
            for (size_t j = i + 1; j < size; ++j)
                step[i] -= row[j] * step[j];
            step[i] /= row[i];
        }
        return step;
    }

    static void writeFloats(const Floats & values, WriteBuffer & buf)
    {
        for (auto value : values)
            writeBinaryLittleEndian(value, buf);
    }

    static void readFloats(Floats & values, ReadBuffer & buf)
    {
        for (auto & value : values)
            readBinaryLittleEndian(value, buf);
    }
};

AggregateFunctionPtr createAggregateFunctionRidgeLogisticRegressionStep(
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

    const bool has_model = argument_types.size() == 4;
    if (!has_model && argument_types.size() != 3)
        throw Exception(
            ErrorCodes::NUMBER_OF_ARGUMENTS_DOESNT_MATCH,
            "Aggregate function {} requires the label, the feature indices and the feature "
            "values, and the model before them in each pass after the first one",
            name);

    const auto model_type = createModelType();
    const auto & model_elements = assert_cast<const DataTypeTuple &>(*model_type).getElements();
    const auto * model = typeid_cast<const DataTypeTuple *>(argument_types[0].get());
    const bool is_model_valid = !has_model
        || (model
            && std::ranges::equal(
                model->getElements(),
                model_elements,
                [](const auto & got, const auto & expected) { return got->equals(*expected); }));

    const size_t first = argument_types.size() - 3;
    const auto * indices = typeid_cast<const DataTypeArray *>(argument_types[first + 1].get());
    const auto * values = typeid_cast<const DataTypeArray *>(argument_types[first + 2].get());
    const bool is_label_valid = WhichDataType(argument_types[first]).isUInt8();
    const bool are_indices_valid
        = indices && WhichDataType(indices->getNestedType()).isNativeUInt();
    const bool are_values_valid = values && WhichDataType(values->getNestedType()).isFloat64();
    if (!is_model_valid || !is_label_valid || !are_indices_valid || !are_values_valid)
    {
        Strings got;
        for (const auto & type : argument_types)
            got.push_back(type->getName());

        throw Exception(
            ErrorCodes::ILLEGAL_TYPE_OF_ARGUMENT,
            "Aggregate function {} requires arguments of types UInt8 or Bool, "
            "Array(UInt8|UInt16|UInt32|UInt64) and Array(Float64), "
            "and {} before them in each pass after the first one, got {}",
            name,
            model_type->getName(),
            fmt::join(got, ", "));
    }

    return std::make_shared<AggregateFunctionRidgeLogisticRegressionStep>(
        argument_types, parameters, features + 1, l2);
}

}

void registerAggregateFunctionRidgeLogisticRegressionStep(AggregateFunctionFactory & factory);
void registerAggregateFunctionRidgeLogisticRegressionStep(AggregateFunctionFactory & factory)
{
    FunctionDocumentation::Description description = R"(
Runs one pass of a logistic regression fit with an L2 (ridge) penalty, by Newton's method.
A recursive CTE repeats the pass until the model converges.

The fit minimizes `sum(log(1 + exp(z)) - y * z) + l2 / 2 * sum(b[j]^2)`,
where `z = b[0] + sum(b[j] * x[j])` for each row.
Here `y` is the label, `x[j]` is the value of feature `j`, `b[j]` is its coefficient,
and `b[0]` is the intercept. The penalty excludes the intercept.

Without the `model` argument, the function runs the first pass.
It reads all rows at the start point: `b[0] = log(p / (1 - p))`,
where `p` is the share of rows with label 1, and zero for the other coefficients.

With the `model` argument, the function reads all rows at the point
`model.coefficients - model.step`.

Each pass returns the model for the next pass:
- If the penalized loss increased, the function keeps the coefficients and halves the step.
- Otherwise it accepts the point and computes the next Newton step, by a Cholesky factorization.
- If no value of the step exceeds `1e-9`, it applies the step and sets `converged`.

If 100 Newton steps do not reach this tolerance, the function throws an exception.

Each row lists only its nonzero features, as indices from 1 to `features` and their values.
The state holds the gradient and the upper triangle of the Hessian.
Its size does not depend on the number of rows.

The recursive part must have a `GROUP BY`, so that it returns no rows after all models converge.
The model must be the same for all rows of a group.
    )";
    FunctionDocumentation::Syntax syntax = R"(
ridgeLogisticRegressionStep(features, l2)([model, ]label, indices, values)
    )";
    FunctionDocumentation::Arguments arguments = {
        {"model", "The result of the previous pass.", {"Tuple"}},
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
        {"features", "The number of features, from 1 to 4096.", {"UInt64"}},
        {"l2", "The L2 penalty. It must be positive.", {"Float64"}},
    };
    FunctionDocumentation::ReturnedValue returned_value = {
        "The model: `coefficients` (the intercept, then one coefficient for each feature), "
        "the pending `step`, the penalized `loss` at the last accepted point, "
        "the number of Newton steps as `iteration`, and `converged`.",
        {"Tuple(coefficients Array(Float64), step Array(Float64), loss Float64, "
         "iteration UInt32, converged Bool)"}};
    FunctionDocumentation::Examples examples = {
    {
        "Fit one model for each key",
        R"(
CREATE TABLE training
(
    model_id UInt32,
    label UInt8,
    indices Array(UInt8),
    values Array(Float64)
)
ENGINE = MergeTree
ORDER BY model_id;

INSERT INTO training VALUES
    (1, 0, [], []),
    (1, 0, [1], [1.]),
    (1, 1, [1], [1.]),
    (1, 1, [1, 2], [1., 2.]),
    (1, 0, [2], [1.]),
    (1, 1, [1, 2], [1., 1.]);

WITH RECURSIVE steps AS
(
    SELECT
        model_id,
        ridgeLogisticRegressionStep(2, 1.0)(label, indices, values) AS fit
    FROM training
    GROUP BY model_id
    UNION ALL
    SELECT
        model_id,
        ridgeLogisticRegressionStep(2, 1.0)(fit, label, indices, values)
    FROM training
    INNER JOIN steps USING (model_id)
    WHERE NOT fit.converged
    GROUP BY model_id
)
SELECT
    model_id,
    fit.coefficients
FROM steps
WHERE fit.converged;
        )",
        R"(
┌─model_id─┬─fit.coefficients────────────────────────────────────────────┐
│        1 │ [-0.8332871253804492,0.7273746897109583,0.5286496864741929] │
└──────────┴─────────────────────────────────────────────────────────────┘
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
        NAME,
        {createAggregateFunctionRidgeLogisticRegressionStep, documentation});
}

}
