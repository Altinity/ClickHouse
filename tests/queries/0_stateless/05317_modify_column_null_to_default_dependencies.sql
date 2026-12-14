DROP TABLE IF EXISTS default_conversion_dependencies_wide;
DROP TABLE IF EXISTS default_conversion_dependencies_compact;
DROP TABLE IF EXISTS default_conversion_dependencies_chain;
DROP TABLE IF EXISTS default_input_missing_in_part;
DROP TABLE IF EXISTS default_missing_input_uses_converted;
DROP TABLE IF EXISTS default_missing_input_uses_deferred;

CREATE TABLE default_conversion_dependencies_wide
(
    source_before UInt32,
    converted_value Nullable(UInt32),
    source_after UInt32
)
ENGINE = MergeTree
ORDER BY tuple()
SETTINGS min_rows_for_wide_part = 0, min_bytes_for_wide_part = 0;

CREATE TABLE default_conversion_dependencies_compact
AS default_conversion_dependencies_wide
ENGINE = MergeTree
ORDER BY tuple()
SETTINGS min_rows_for_wide_part = 1000000, min_bytes_for_wide_part = 1000000000;

-- Keep the original Nullable data on disk so SELECT must perform the conversion.
SYSTEM STOP MERGES default_conversion_dependencies_wide;
SYSTEM STOP MERGES default_conversion_dependencies_compact;

INSERT INTO default_conversion_dependencies_wide VALUES (10, NULL, 100), (20, 7, 200);
INSERT INTO default_conversion_dependencies_compact VALUES (10, NULL, 100), (20, 7, 200);

ALTER TABLE default_conversion_dependencies_wide
    MODIFY COLUMN converted_value UInt32 DEFAULT source_before + source_after
    SETTINGS mutations_sync = 0, alter_sync = 0;
ALTER TABLE default_conversion_dependencies_compact
    MODIFY COLUMN converted_value UInt32 DEFAULT source_before + source_after
    SETTINGS mutations_sync = 0, alter_sync = 0;

-- Request both DEFAULT inputs explicitly: this tests retention of available inputs.
-- Their types match the part, but skipping them in the conversion block makes
-- evaluation of ifNull(converted_value, source_before + source_after) fail.
SELECT source_before, converted_value, source_after
FROM default_conversion_dependencies_wide
ORDER BY source_before;

SELECT source_before, converted_value, source_after
FROM default_conversion_dependencies_compact
ORDER BY source_before;

-- Neither of the DEFAULT inputs is selected here, so they have to be added to the columns that are read
SELECT converted_value
FROM default_conversion_dependencies_wide
ORDER BY converted_value;

SELECT converted_value
FROM default_conversion_dependencies_compact
ORDER BY converted_value;

-- The PREWHERE step reads source_before, and the conversion of converted_value in the next step still needs it
SELECT source_before, converted_value
FROM default_conversion_dependencies_wide
PREWHERE source_before > 0
WHERE converted_value > 0
ORDER BY source_before;

SELECT source_before, converted_value
FROM default_conversion_dependencies_compact
PREWHERE source_before > 0
WHERE converted_value > 0
ORDER BY source_before;

CREATE TABLE default_conversion_dependencies_chain
(
    source UInt32,
    middle Nullable(UInt32),
    outer_value Nullable(UInt32)
)
ENGINE = MergeTree
ORDER BY tuple();

SYSTEM STOP MERGES default_conversion_dependencies_chain;

INSERT INTO default_conversion_dependencies_chain VALUES (42, NULL, NULL), (1, 5, 9);

ALTER TABLE default_conversion_dependencies_chain
    MODIFY COLUMN middle UInt32 DEFAULT source,
    MODIFY COLUMN outer_value UInt32 DEFAULT middle + 1000
    SETTINGS mutations_sync = 0, alter_sync = 0;

-- Only outer_value is selected so its DEFAULT needs middle, which then needs source for its own DEFAULT
SELECT outer_value
FROM default_conversion_dependencies_chain
ORDER BY outer_value;

CREATE TABLE default_input_missing_in_part
(
    a UInt32,
    x Nullable(UInt32)
)
ENGINE = MergeTree
ORDER BY tuple();

SYSTEM STOP MERGES default_input_missing_in_part;

INSERT INTO default_input_missing_in_part VALUES (1, NULL), (2, 7);

-- Adding y only changes metadata, so the existing part doesn't have it
ALTER TABLE default_input_missing_in_part ADD COLUMN y UInt32 DEFAULT 100;

-- The conversion of x needs a, which is in the part, and y, which isn't
ALTER TABLE default_input_missing_in_part
    MODIFY COLUMN x UInt32 DEFAULT y + a
    SETTINGS mutations_sync = 0, alter_sync = 0;

SELECT a, x, y
FROM default_input_missing_in_part
ORDER BY a;

-- Neither of the inputs is selected here
SELECT x
FROM default_input_missing_in_part
ORDER BY x;

CREATE TABLE default_missing_input_uses_converted
(
    a Nullable(UInt32),
    x Nullable(UInt32)
)
ENGINE = MergeTree
ORDER BY tuple();

SYSTEM STOP MERGES default_missing_input_uses_converted;

INSERT INTO default_missing_input_uses_converted VALUES (NULL, NULL), (2, 7);

ALTER TABLE default_missing_input_uses_converted ADD COLUMN y UInt32 DEFAULT coalesce(a, 0);

-- y isn't in the part, so it has to be computed from a after a's own conversion, giving 5 and not 0
ALTER TABLE default_missing_input_uses_converted
    MODIFY COLUMN a UInt32 DEFAULT 5,
    MODIFY COLUMN x UInt32 DEFAULT y + 1
    SETTINGS mutations_sync = 0, alter_sync = 0;

SELECT a, x, y
FROM default_missing_input_uses_converted
ORDER BY a;

SELECT x
FROM default_missing_input_uses_converted
ORDER BY x;

CREATE TABLE default_missing_input_uses_deferred
(
    a Nullable(UInt32),
    x Nullable(UInt32)
)
ENGINE = MergeTree
ORDER BY tuple();

SYSTEM STOP MERGES default_missing_input_uses_deferred;

INSERT INTO default_missing_input_uses_deferred VALUES (NULL, NULL), (2, 7);

ALTER TABLE default_missing_input_uses_deferred ADD COLUMN b UInt32 DEFAULT 9;
ALTER TABLE default_missing_input_uses_deferred ADD COLUMN y UInt32 DEFAULT a;

-- Neither b nor y is in the part, so b has to be computed first, then a converted, then y computed from the converted a
ALTER TABLE default_missing_input_uses_deferred
    MODIFY COLUMN a UInt32 DEFAULT b,
    MODIFY COLUMN x UInt32 DEFAULT y
    SETTINGS mutations_sync = 0, alter_sync = 0;

SELECT a, x, y
FROM default_missing_input_uses_deferred
ORDER BY a;

SELECT x
FROM default_missing_input_uses_deferred
ORDER BY x;

DROP TABLE default_conversion_dependencies_wide;
DROP TABLE default_conversion_dependencies_compact;
DROP TABLE default_conversion_dependencies_chain;
DROP TABLE default_input_missing_in_part;
DROP TABLE default_missing_input_uses_converted;
DROP TABLE default_missing_input_uses_deferred;
