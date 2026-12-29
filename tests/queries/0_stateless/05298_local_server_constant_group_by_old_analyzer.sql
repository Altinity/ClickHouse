-- A local query has one server, so a folded server constant is an ordinary GROUP BY constant.
-- `enable_analyzer = 0` is accepted but ignored since 26.10, so this runs with the analyzer.
-- https://github.com/Altinity/ClickHouse/pull/2490

SELECT count() FROM numbers(3) GROUP BY hostName() SETTINGS enable_analyzer = 0;

-- The analyzer validates the types of explicit GROUP BY keys before it removes constant ones.
SELECT count() FROM numbers(3) GROUP BY CAST(hostName(), 'Dynamic') SETTINGS enable_analyzer = 0; -- { serverError ILLEGAL_COLUMN }

SELECT count() FROM numbers(3) GROUP BY [CAST(hostName(), 'Dynamic')] SETTINGS enable_analyzer = 0; -- { serverError ILLEGAL_COLUMN }
