-- Substring, case-insensitive and typo-tolerant name search via pg_trgm.
-- Requires the pg_trgm contrib extension (package postgresql18-contrib on PGDG).
-- Query with ILIKE '%term%' or similarity()/<% operators to use these.

CREATE EXTENSION IF NOT EXISTS pg_trgm;

CREATE INDEX IF NOT EXISTS ix_drug_name_trgm              ON drug USING gin (drug_name gin_trgm_ops);
CREATE INDEX IF NOT EXISTS ix_active_ingredient_name_trgm ON active_ingredient USING gin (name gin_trgm_ops);
CREATE INDEX IF NOT EXISTS ix_ingredient_indication_trgm  ON ingredient_indication USING gin (indication gin_trgm_ops);

-- Full-text search on the free-text interaction sentence. Query with
-- to_tsvector('english', example_sentence) @@ plainto_tsquery('english', '...').
CREATE INDEX IF NOT EXISTS ix_drug_interaction_example_fts
    ON drug_interaction USING gin (to_tsvector('english', example_sentence));
