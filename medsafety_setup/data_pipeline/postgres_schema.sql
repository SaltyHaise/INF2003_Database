-- INF2003 G61 drug reference tables. Load with:  psql -d <db> -f schema.sql
-- Run from the folder containing the CSVs produced by process.py.
BEGIN;

CREATE TABLE active_ingredient (
    ingredient_id   INT PRIMARY KEY,
    name            TEXT NOT NULL UNIQUE,           -- base moiety, e.g. METFORMIN
    description     TEXT                            -- plain-language summary (HF [5]), may be NULL
);

CREATE TABLE drug (
    drug_id            INT PRIMARY KEY,
    drug_name          TEXT NOT NULL,              -- brand or generic product name
    dosage_form        TEXT,                       -- TABLET, EXTENDED RELEASE
    route              TEXT,                       -- ORAL
    strength           TEXT,
    marketing_status   TEXT CHECK (marketing_status IN ('Prescription','OTC')),
    is_reference_drug  BOOLEAN,
    appl_nos           TEXT,                       -- FDA application numbers, ';'-separated
    UNIQUE (drug_name, dosage_form, route, strength)
);

CREATE TABLE drug_ingredient (
    drug_id              INT REFERENCES drug(drug_id),
    ingredient_id        INT REFERENCES active_ingredient(ingredient_id),
    ingredient_salt_form TEXT,                     -- METFORMIN HYDROCHLORIDE
    ingredient_strength  TEXT,
    PRIMARY KEY (drug_id, ingredient_id)
);

CREATE TABLE drug_interaction (
    interaction_id      INT PRIMARY KEY,
    ingredient_a_id     INT NOT NULL REFERENCES active_ingredient(ingredient_id),
    ingredient_b_id     INT NOT NULL REFERENCES active_ingredient(ingredient_id),
    effect              TEXT NOT NULL,             -- bleeding_risk, qt_prolongation, ...
    direction           TEXT,                      -- increase / decrease / unspecified
    label_says_avoid    BOOLEAN,
    evidence_count      INT,                       -- label sentences supporting this row
    sentence_names_both BOOLEAN,                   -- example sentence names both drugs
    example_sentence    TEXT,
    CHECK (ingredient_a_id < ingredient_b_id),
    UNIQUE (ingredient_a_id, ingredient_b_id, effect)
);
-- The safety check looks up "anything interacting with ingredient X" from either side.
CREATE INDEX ix_ddi_b ON drug_interaction (ingredient_b_id);   -- a is covered by the UNIQUE index

CREATE TABLE ingredient_indication (
    ingredient_id INT REFERENCES active_ingredient(ingredient_id),
    indication    TEXT,
    description   TEXT,
    source        TEXT CHECK (source IN ('kaggle','huggingface')),
    PRIMARY KEY (ingredient_id, indication)
);

CREATE TABLE side_effect (
    side_effect_id INT PRIMARY KEY,
    name           TEXT NOT NULL UNIQUE
);

CREATE TABLE has_side_effect (
    ingredient_id  INT REFERENCES active_ingredient(ingredient_id),
    side_effect_id INT REFERENCES side_effect(side_effect_id),
    PRIMARY KEY (ingredient_id, side_effect_id)
);

\copy active_ingredient     FROM 'active_ingredient.csv'     CSV HEADER
\copy drug                  FROM 'drug.csv'                  CSV HEADER
\copy drug_ingredient       FROM 'drug_ingredient.csv'       CSV HEADER
\copy drug_interaction      FROM 'drug_interaction.csv'      CSV HEADER
\copy ingredient_indication FROM 'ingredient_indication.csv' CSV HEADER

\copy side_effect          FROM 'side_effect.csv'          CSV HEADER
\copy has_side_effect      FROM 'has_side_effect.csv'      CSV HEADER

COMMIT;

-- Example safety check: interactions between a proposed drug and a patient's active drugs.
-- SELECT DISTINCT ia.name, ib.name, x.effect, x.direction, x.example_sentence
-- FROM drug_ingredient p
-- JOIN drug_ingredient c ON c.drug_id = ANY(:active_drug_ids)
-- JOIN drug_interaction x ON (x.ingredient_a_id, x.ingredient_b_id) =
--      (LEAST(p.ingredient_id, c.ingredient_id), GREATEST(p.ingredient_id, c.ingredient_id))
-- JOIN active_ingredient ia ON ia.ingredient_id = x.ingredient_a_id
-- JOIN active_ingredient ib ON ib.ingredient_id = x.ingredient_b_id
-- WHERE p.drug_id = :proposed_drug_id;
