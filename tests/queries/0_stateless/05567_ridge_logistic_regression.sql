-- NumPy 2.5.5 computed the expected coefficients outside ClickHouse,
-- with the same Newton steps and step halving as `RidgeLogisticFit`.

DROP TABLE IF EXISTS training;
DROP TABLE IF EXISTS expected;
DROP TABLE IF EXISTS states;

CREATE TABLE training
(
    model UInt8,
    label UInt8,
    idx Array(UInt8),
    val Array(Float64)
)
ENGINE = MergeTree
ORDER BY tuple();

INSERT INTO training
SELECT
    number % 2 AS model,
    toUInt8(
        cityHash64(number, 'label') % 100
            < 3 + 4 * arrayCount(t -> t > 0, touches) + arraySum(touches)
    ) AS label,
    arrayFilter(j -> xs[j] != 0, range(1, 8))::Array(UInt8) AS idx,
    arrayFilter(v -> v != 0, xs) AS val
FROM
(
    SELECT
        number,
        arrayMap(
            c -> if(
                cityHash64(number, c) % 4 = 0,
                1 + cityHash64(number, c, 'touches') % 5,
                0),
            range(3)
        ) AS touches,
        arrayConcat(
            arrayMap(t -> toFloat64(t > 0), touches),
            arrayMap(t -> log1p(t), touches),
            [log1p(arraySum(touches))]
        ) AS xs
    FROM numbers(4000)
);

CREATE TABLE expected
(
    fit String,
    coefficients Array(Float64)
)
ENGINE = Memory;

INSERT INTO expected VALUES
(
    'pooled',
    [
        -3.439168697737293,
        0.5897881531631639,
        0.8756177830699703,
        0.6459171035812938,
        -0.34793001790971095,
        -0.5367825392832677,
        -0.5132961060006362,
        0.8050592289955617
    ]
),
(
    'pooled with an unused feature',
    [
        -3.439168697737293,
        0.5897881531631644,
        0.8756177830699698,
        0.6459171035812935,
        -0.34793001790971106,
        -0.5367825392832677,
        -0.513296106000636,
        0.8050592289955618,
        0.0
    ]
),
(
    'model 0',
    [
        -3.347927436994815,
        0.6966054088602369,
        0.7572456051887169,
        0.4944445756590865,
        -0.40247373873112546,
        -0.3401179606767728,
        -0.308337619967955,
        0.6599485034019483
    ]
),
(
    'model 1',
    [
        -3.463606192117042,
        0.326224324310386,
        0.7617324247809045,
        0.6043055873757139,
        -0.06877669068668835,
        -0.4395147967890176,
        -0.4486598460153232,
        0.7546215766874095
    ]
);

SELECT 'pooled fit';
WITH (SELECT coefficients FROM expected WHERE fit = 'pooled') AS reference
SELECT
    length(coefficients),
    arrayMax(arrayMap((c, r) -> abs(c - r), coefficients, reference)) < 1e-9
FROM
(
    SELECT ridgeLogisticRegression(7, 1.0)(label, idx, val) AS coefficients
    FROM training
);

SELECT 'feature without values';
WITH (SELECT coefficients FROM expected WHERE fit = 'pooled with an unused feature') AS reference
SELECT
    coefficients[9],
    arrayMax(arrayMap((c, r) -> abs(c - r), coefficients, reference)) < 1e-9
FROM
(
    SELECT ridgeLogisticRegression(8, 1)(label, idx, val) AS coefficients
    FROM training
);

SELECT 'one fit per model';
SELECT
    model,
    arrayMax(arrayMap((c, r) -> abs(c - r), fits.coefficients, expected.coefficients)) < 1e-9
FROM
(
    SELECT
        model,
        ridgeLogisticRegression(7, 1.0)(label::Bool, idx, val) AS coefficients
    FROM training
    GROUP BY model
) AS fits
INNER JOIN expected ON expected.fit = concat('model ', toString(fits.model))
ORDER BY model;

SELECT 'merge of stored states';
CREATE TABLE states
(
    part UInt8,
    state AggregateFunction(
        ridgeLogisticRegression(7, 1.0),
        UInt8,
        Array(UInt8),
        Array(Float64))
)
ENGINE = MergeTree
ORDER BY part;

INSERT INTO states
SELECT
    cityHash64(label, idx, val) % 5 AS part,
    ridgeLogisticRegressionState(7, 1.0)(label, idx, val)
FROM training
GROUP BY part;

WITH (SELECT coefficients FROM expected WHERE fit = 'pooled') AS reference
SELECT arrayMax(arrayMap((c, r) -> abs(c - r), coefficients, reference)) < 1e-9
FROM
(
    SELECT ridgeLogisticRegressionMerge(7, 1.0)(state) AS coefficients
    FROM states
);

SELECT 'errors';
SELECT ridgeLogisticRegression(7)(label, idx, val)
FROM training; -- { serverError NUMBER_OF_ARGUMENTS_DOESNT_MATCH }
SELECT ridgeLogisticRegression(7.0, 1.0)(label, idx, val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT ridgeLogisticRegression(0, 1.0)(label, idx, val)
FROM training; -- { serverError ARGUMENT_OUT_OF_BOUND }
SELECT ridgeLogisticRegression(65536, 1.0)(label, idx, val)
FROM training; -- { serverError ARGUMENT_OUT_OF_BOUND }
SELECT ridgeLogisticRegression(7, 0)(label, idx, val)
FROM training; -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(7, 1.0)(label, idx)
FROM training; -- { serverError NUMBER_OF_ARGUMENTS_DOESNT_MATCH }
SELECT ridgeLogisticRegression(7, 1.0)(toFloat64(label), idx, val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT ridgeLogisticRegression(7, 1.0)(label, arrayMap(i -> toInt8(i), idx), val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT ridgeLogisticRegression(7, 1.0)(label, idx, arrayMap(v -> toFloat32(v), val))
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT ridgeLogisticRegression(2, 1.0)(
    1, [1, 2], [1.]); -- { serverError SIZES_OF_ARRAYS_DONT_MATCH }
SELECT ridgeLogisticRegression(2, 1.0)(1, [0], [1.]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(2, 1.0)(1, [3], [1.]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(2, 1.0)(1, [2, 1], [1., 1.]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(2, 1.0)(1, [1, 1], [1., 1.]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(2, 1.0)(1, [1], [inf]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(2, 1.0)(2, [1], [1.]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(2, 1.0)(1, [1], [1.]); -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegression(7, 1.0)(label, idx, val)
FROM training WHERE label = 0; -- { serverError BAD_ARGUMENTS }
SELECT finalizeAggregation(
    CAST(
        unhex('010101000500000000000000F03F')
        AS AggregateFunction(
            ridgeLogisticRegression(3, 1.0),
            UInt8,
            Array(UInt8),
            Array(Float64)))); -- { serverError INCORRECT_DATA }

DROP TABLE states;
DROP TABLE expected;
DROP TABLE training;
