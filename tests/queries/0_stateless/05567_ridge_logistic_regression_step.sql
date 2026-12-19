-- The expected coefficients come from an implementation of the same Newton steps
-- and step halving in NumPy 2.5.5. That implementation is not in this repository.

DROP TABLE IF EXISTS training;
DROP TABLE IF EXISTS overshoot;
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
ORDER BY model;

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

-- The first Newton step from the start point increases the loss, so the fit must halve it.
CREATE TABLE overshoot
(
    label UInt8,
    idx Array(UInt16),
    val Array(Float64)
)
ENGINE = MergeTree
ORDER BY tuple();

INSERT INTO overshoot
SELECT
    toUInt8(arraySum(touches) >= 9 AND cityHash64(number, 'label') % 10 < 8) AS label,
    arrayFilter(j -> xs[j] != 0, range(1, 8))::Array(UInt16) AS idx,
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
            arrayMap(t -> toFloat64(t * t), touches),
            [toFloat64(arraySum(touches))]
        ) AS xs
    FROM numbers(20000)
);

CREATE TABLE expected
(
    name String,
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
),
(
    'overshoot',
    [
        -17.279775601241965,
        0.7301525858349999,
        0.46291740133764303,
        0.12953311214867513,
        0.09993766649363399,
        0.11568907729760107,
        0.11116359064859122,
        1.3373409612477785
    ]
);

SELECT 'one fit per model';
WITH RECURSIVE steps AS
(
    SELECT
        model,
        ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) AS fit
    FROM training
    GROUP BY model
    UNION ALL
    SELECT
        model,
        ridgeLogisticRegressionStep(7, 1.0)(fit, label, idx, val)
    FROM training
    INNER JOIN steps USING (model)
    WHERE NOT fit.converged
    GROUP BY model
)
SELECT
    model,
    arrayMax(arrayMap((c, r) -> abs(c - r), fit.coefficients, expected.coefficients)) < 1e-9
FROM steps
INNER JOIN expected ON expected.name = concat('model ', toString(model))
WHERE fit.converged
ORDER BY model;

SELECT 'pooled fit with an unused feature';
WITH RECURSIVE steps AS
(
    SELECT
        toUInt32(0) AS pass,
        ridgeLogisticRegressionStep(8, 1)(label::Bool, idx, val) AS fit
    FROM training
    UNION ALL
    SELECT
        toUInt32(pass + 1),
        ridgeLogisticRegressionStep(8, 1)(fit, label::Bool, idx, val)
    FROM training
    CROSS JOIN steps
    WHERE NOT fit.converged
    GROUP BY pass
)
SELECT
    length(fit.coefficients),
    fit.coefficients[9],
    arrayMax(
        arrayMap(
            (c, r) -> abs(c - r),
            arrayPopBack(fit.coefficients),
            expected.coefficients)
    ) < 1e-9
FROM steps
INNER JOIN expected ON expected.name = 'pooled'
WHERE fit.converged;

SELECT 'fit with one halved step';
WITH RECURSIVE steps AS
(
    SELECT
        toUInt32(0) AS pass,
        ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) AS fit
    FROM overshoot
    UNION ALL
    SELECT
        toUInt32(pass + 1),
        ridgeLogisticRegressionStep(7, 1.0)(fit, label, idx, val)
    FROM overshoot
    CROSS JOIN steps
    WHERE NOT fit.converged
    GROUP BY pass
)
SELECT
    countIf(fit.iteration = 0),
    arrayMax(
        arrayMap(
            (c, r) -> abs(c - r),
            anyIf(fit.coefficients, fit.converged),
            any(expected.coefficients))
    ) < 1e-9
FROM steps
INNER JOIN expected ON expected.name = 'overshoot';

SELECT 'merge of stored states';
CREATE TABLE states
ENGINE = MergeTree
ORDER BY part AS
WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT
    cityHash64(label, idx, val) % 5 AS part,
    ridgeLogisticRegressionStepState(7, 1.0)(start, label, idx, val) AS state
FROM training
GROUP BY part;

WITH
    (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start,
    (SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, idx, val) FROM training) AS direct,
    (SELECT ridgeLogisticRegressionStepMerge(7, 1.0)(state) FROM states) AS merged
SELECT
    length(merged.step),
    arrayMax(arrayMap((m, d) -> abs(m - d), merged.step, direct.step)) < 1e-12,
    abs(merged.loss - direct.loss) < 1e-9;

SELECT 'errors';
SELECT ridgeLogisticRegressionStep(7)(label, idx, val)
FROM training; -- { serverError NUMBER_OF_ARGUMENTS_DOESNT_MATCH }
SELECT ridgeLogisticRegressionStep(7.0, 1.0)(label, idx, val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT ridgeLogisticRegressionStep(0, 1.0)(label, idx, val)
FROM training; -- { serverError ARGUMENT_OUT_OF_BOUND }
SELECT ridgeLogisticRegressionStep(4097, 1.0)(label, idx, val)
FROM training; -- { serverError ARGUMENT_OUT_OF_BOUND }
SELECT ridgeLogisticRegressionStep(7, 0)(label, idx, val)
FROM training; -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx)
FROM training; -- { serverError NUMBER_OF_ARGUMENTS_DOESNT_MATCH }
SELECT ridgeLogisticRegressionStep(7, 1.0)(toFloat64(label), idx, val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }
SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val)
FROM training
WHERE label = 0; -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val)
FROM training
WHERE label = 2; -- { serverError BAD_ARGUMENTS }
SELECT ridgeLogisticRegressionStep(7, 1.0)(label, [8], [1.])
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start.coefficients, label, idx, val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, toFloat64(label), idx, val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, arrayMap(i -> toInt8(i), idx), val)
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, idx, arrayMap(v -> toFloat32(v), val))
FROM training; -- { serverError ILLEGAL_TYPE_OF_ARGUMENT }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(8, 1.0)(start, label, idx, val)
FROM training; -- { serverError BAD_ARGUMENTS }

SELECT ridgeLogisticRegressionStep(7, 1.0)(fit, label, idx, val)
FROM training
CROSS JOIN (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) AS fit FROM training) AS start
WHERE label = 2; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, [1, 2], [1.])
FROM training; -- { serverError SIZES_OF_ARRAYS_DONT_MATCH }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, [0], [1.])
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, [8], [1.])
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, [2, 1], [1., 1.])
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, [1, 1], [1., 1.])
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, label, [1], [inf])
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) FROM training) AS start
SELECT ridgeLogisticRegressionStep(7, 1.0)(start, 2, idx, val)
FROM training; -- { serverError BAD_ARGUMENTS }

WITH (SELECT fit FROM
    (
        WITH RECURSIVE steps AS
        (
            SELECT
                toUInt32(0) AS pass,
                ridgeLogisticRegressionStep(7, 1.0)(label, idx, val) AS fit
            FROM training
            UNION ALL
            SELECT
                toUInt32(pass + 1),
                ridgeLogisticRegressionStep(7, 1.0)(fit, label, idx, val)
            FROM training
            CROSS JOIN steps
            WHERE NOT fit.converged
            GROUP BY pass
        )
        SELECT fit
        FROM steps
        WHERE fit.converged
    )) AS converged
SELECT ridgeLogisticRegressionStep(7, 1.0)(converged, label, idx, val)
FROM training; -- { serverError BAD_ARGUMENTS }

DROP TABLE states;
DROP TABLE expected;
DROP TABLE overshoot;
DROP TABLE training;
