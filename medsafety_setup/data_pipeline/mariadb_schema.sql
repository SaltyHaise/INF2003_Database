-- INF2003 G61 drug reference tables - MariaDB version.
--
-- How to run (from a terminal, inside the clean_csv folder):
--     mariadb --local-infile=1 --default-character-set=utf8mb4 -u root -p
--     MariaDB> source ../scripts/mariadb_schema.sql
--
-- The CSV paths below are relative to the folder you started `mariadb` from.
-- If you get "The used command is not allowed", run once as root:
--     SET GLOBAL local_infile = 1;
-- Do NOT open and re-save the CSVs in Excel first: it strips leading zeros
-- (FDA application numbers), changes the encoding and can split long sentences.

CREATE DATABASE IF NOT EXISTS medsafety CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
USE medsafety;

SET FOREIGN_KEY_CHECKS = 0;
DROP TABLE IF EXISTS has_side_effect, side_effect, ingredient_indication,
                     drug_interaction, drug_ingredient, drug, active_ingredient;
SET FOREIGN_KEY_CHECKS = 1;

CREATE TABLE active_ingredient (
    ingredient_id  INT PRIMARY KEY,
    name           VARCHAR(100) NOT NULL UNIQUE,      -- base moiety, e.g. METFORMIN
    description    VARCHAR(255) NULL                  -- plain-language summary, may be NULL
) ENGINE=InnoDB;

CREATE TABLE drug (
    drug_id            INT PRIMARY KEY,
    drug_name          VARCHAR(150) NOT NULL,         -- brand or generic product name
    dosage_form        VARCHAR(80),                   -- TABLET, EXTENDED RELEASE
    route              VARCHAR(100),                  -- ORAL
    strength           VARCHAR(200),
    marketing_status   ENUM('Prescription','OTC') NOT NULL,
    is_reference_drug  BOOLEAN NOT NULL,
    appl_nos           VARCHAR(400),                  -- FDA application numbers, ';'-separated
    INDEX ix_drug_name (drug_name)                    -- prescribing screen searches by name
) ENGINE=InnoDB;

CREATE TABLE drug_ingredient (
    drug_id              INT NOT NULL,
    ingredient_id        INT NOT NULL,
    ingredient_salt_form VARCHAR(100),                -- METFORMIN HYDROCHLORIDE
    ingredient_strength  VARCHAR(150),
    PRIMARY KEY (drug_id, ingredient_id),
    INDEX ix_di_ingredient (ingredient_id),
    FOREIGN KEY (drug_id)       REFERENCES drug(drug_id),
    FOREIGN KEY (ingredient_id) REFERENCES active_ingredient(ingredient_id)
) ENGINE=InnoDB;

CREATE TABLE drug_interaction (
    interaction_id      INT PRIMARY KEY,
    ingredient_a_id     INT NOT NULL,
    ingredient_b_id     INT NOT NULL,
    effect              VARCHAR(40) NOT NULL,         -- bleeding_risk, qt_prolongation, ...
    direction           ENUM('increase','decrease','unspecified') NOT NULL,
    label_says_avoid    BOOLEAN NOT NULL,
    evidence_count      INT NOT NULL,                 -- label sentences supporting this row
    sentence_names_both BOOLEAN NOT NULL,             -- example sentence names both drugs
    example_sentence    TEXT,
    UNIQUE KEY uq_pair_effect (ingredient_a_id, ingredient_b_id, effect),
    INDEX ix_ddi_b (ingredient_b_id),                 -- lookups from either side of the pair
    CONSTRAINT ck_pair_order CHECK (ingredient_a_id < ingredient_b_id),
    FOREIGN KEY (ingredient_a_id) REFERENCES active_ingredient(ingredient_id),
    FOREIGN KEY (ingredient_b_id) REFERENCES active_ingredient(ingredient_id)
) ENGINE=InnoDB;

CREATE TABLE ingredient_indication (
    ingredient_id  INT NOT NULL,
    indication     VARCHAR(100) NOT NULL,
    description    VARCHAR(255) NULL,
    source         ENUM('kaggle','huggingface') NOT NULL,
    PRIMARY KEY (ingredient_id, indication),
    FOREIGN KEY (ingredient_id) REFERENCES active_ingredient(ingredient_id)
) ENGINE=InnoDB;

CREATE TABLE side_effect (
    side_effect_id INT PRIMARY KEY,
    name           VARCHAR(100) NOT NULL UNIQUE
) ENGINE=InnoDB;

CREATE TABLE has_side_effect (
    ingredient_id  INT NOT NULL,
    side_effect_id INT NOT NULL,
    PRIMARY KEY (ingredient_id, side_effect_id),
    FOREIGN KEY (ingredient_id)  REFERENCES active_ingredient(ingredient_id),
    FOREIGN KEY (side_effect_id) REFERENCES side_effect(side_effect_id)
) ENGINE=InnoDB;

-- ---------------------------------------------------------------------------
-- Load. Parents before children so the foreign keys are satisfied.
-- Blank CSV fields become NULL (NULLIF); "True"/"False" become 1/0.
-- ---------------------------------------------------------------------------
LOAD DATA LOCAL INFILE 'active_ingredient.csv' INTO TABLE active_ingredient
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (ingredient_id, name, @descr)
  SET description = NULLIF(@descr, '');

LOAD DATA LOCAL INFILE 'drug.csv' INTO TABLE drug
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (drug_id, drug_name, @form, @route, @strength, marketing_status, @ref, appl_nos)
  SET dosage_form = NULLIF(@form, ''), route = NULLIF(@route, ''),
      strength = NULLIF(@strength, ''), is_reference_drug = (@ref = 'True');

LOAD DATA LOCAL INFILE 'drug_ingredient.csv' INTO TABLE drug_ingredient
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (drug_id, ingredient_id, ingredient_salt_form, @st)
  SET ingredient_strength = NULLIF(@st, '');

LOAD DATA LOCAL INFILE 'drug_interaction.csv' INTO TABLE drug_interaction
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (interaction_id, ingredient_a_id, ingredient_b_id, effect, direction,
   @avoid, evidence_count, @both, example_sentence)
  SET label_says_avoid = (@avoid = 'True'), sentence_names_both = (@both = 'True');

LOAD DATA LOCAL INFILE 'ingredient_indication.csv' INTO TABLE ingredient_indication
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (ingredient_id, indication, @descr, source)
  SET description = NULLIF(@descr, '');

LOAD DATA LOCAL INFILE 'side_effect.csv' INTO TABLE side_effect
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (side_effect_id, name);

LOAD DATA LOCAL INFILE 'has_side_effect.csv' INTO TABLE has_side_effect
  CHARACTER SET utf8mb4 FIELDS TERMINATED BY ',' OPTIONALLY ENCLOSED BY '"'
  LINES TERMINATED BY '\n' IGNORE 1 LINES
  (ingredient_id, side_effect_id);

-- Check: every count should match the row counts in _report.json.
SELECT 'active_ingredient' AS tbl, COUNT(*) AS n FROM active_ingredient
UNION ALL SELECT 'drug', COUNT(*) FROM drug
UNION ALL SELECT 'drug_ingredient', COUNT(*) FROM drug_ingredient
UNION ALL SELECT 'drug_interaction', COUNT(*) FROM drug_interaction
UNION ALL SELECT 'ingredient_indication', COUNT(*) FROM ingredient_indication
UNION ALL SELECT 'side_effect', COUNT(*) FROM side_effect
UNION ALL SELECT 'has_side_effect', COUNT(*) FROM has_side_effect;

-- Example safety check: interactions between a proposed drug and a patient's
-- active drugs (replace the IDs). Works because pairs are stored smaller-ID first.
-- SELECT DISTINCT ia.name, ib.name, x.effect, x.direction, x.example_sentence
-- FROM drug_ingredient p
-- JOIN drug_ingredient c ON c.drug_id IN (101, 202)            -- patient's active drugs
-- JOIN drug_interaction x
--   ON x.ingredient_a_id = LEAST(p.ingredient_id, c.ingredient_id)
--  AND x.ingredient_b_id = GREATEST(p.ingredient_id, c.ingredient_id)
-- JOIN active_ingredient ia ON ia.ingredient_id = x.ingredient_a_id
-- JOIN active_ingredient ib ON ib.ingredient_id = x.ingredient_b_id
-- WHERE p.drug_id = 303;                                         -- proposed drug
