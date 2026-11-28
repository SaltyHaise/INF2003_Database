-- Core indexes for the medsafety schema: plain B-tree, partial, and built-in GiST only.
-- No extensions needed. Idempotent (IF NOT EXISTS).
-- Apply to a disposable database. Do not apply to the populated medsafety DB without approval.

-- Patient -> diagnoses: first hop of every safety check.
CREATE INDEX IF NOT EXISTS ix_diagnosis_nric        ON Diagnosis (NRIC);

-- Reverse lookups and FK delete checks.
CREATE INDEX IF NOT EXISTS ix_diagnosis_doctorid    ON Diagnosis (DoctorID);
CREATE INDEX IF NOT EXISTS ix_diagnosis_diseaseid   ON Diagnosis (DiseaseID);
CREATE INDEX IF NOT EXISTS ix_has_side_effect_se    ON has_side_effect (side_effect_id);

-- Active medications: partial covering index (index-only scans for the common query).
CREATE INDEX IF NOT EXISTS ix_prescription_approved_cover
    ON Prescription (DiagnosisID)
    INCLUDE (PrescriptionTemplateID, PrescriptionStart, PrescriptionEnd)
    WHERE ReviewStatus = 'Approved';

-- Pharmacist review queue.
CREATE INDEX IF NOT EXISTS ix_prescription_pending  ON Prescription (DiagnosisID)
    WHERE ReviewStatus = 'Pending';

-- Template -> drug joins.
CREATE INDEX IF NOT EXISTS ix_prescriptiontemplate_drugid ON PrescriptionTemplate (DrugID);

-- Reverse allergy lookup ("who is allergic to X"). PK (NRIC, IngredientID) covers by-patient.
CREATE INDEX IF NOT EXISTS ix_isallergicto_ingredient ON IsAllergicTo (IngredientID);

-- "Active on date D": PrescriptionStart <= D AND (PrescriptionEnd IS NULL OR PrescriptionEnd >= D).
-- A NULL end becomes an unbounded range, so this covers open-ended prescriptions too.
-- Query with the same expression, e.g. WHERE daterange(PrescriptionStart, PrescriptionEnd, '[]') @> CURRENT_DATE.
CREATE INDEX IF NOT EXISTS ix_prescription_active_range ON Prescription
    USING gist (daterange(PrescriptionStart, PrescriptionEnd, '[]'));
