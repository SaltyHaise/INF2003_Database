"""
INF2003 G61 - drug reference data pipeline.

Turns the raw datasets into one clean CSV per table, ready for PostgreSQL COPY.

Usage:
    python3 process.py <raw_dir> <out_dir>

raw_dir must contain:
    Products.txt, MarketingStatus.txt                     (Drugs@FDA [2])
    med/Medicine_description.xlsx                         (Kaggle [3])
    ddi/ddi_pubchem_resolved_qc_with_atc.csv              (Zenodo DDI [4])
    hf/medical_medicine_dataset.jsonl                     (Hugging Face [5])
"""
import json
import re
import sys
from collections import Counter
from pathlib import Path

import pandas as pd

RAW = Path(sys.argv[1])
OUT = Path(sys.argv[2])
OUT.mkdir(parents=True, exist_ok=True)
report = {}

# ---------------------------------------------------------------------------
# Name normalisation - the single function every source goes through.
# ActiveIngredient rows hold the *base moiety* (e.g. METFORMIN), so that
# "METFORMIN HYDROCHLORIDE" (FDA) and "Metformin" (DDI) land on the same row.
# ---------------------------------------------------------------------------
SALT_WORDS = {
    "HYDROCHLORIDE", "HCL", "DIHYDROCHLORIDE", "HYDROBROMIDE", "BROMIDE", "CHLORIDE",
    "SODIUM", "POTASSIUM", "CALCIUM", "MAGNESIUM", "ZINC", "LITHIUM", "DISODIUM",
    "MALEATE", "BESYLATE", "BESILATE", "MESYLATE", "MESILATE", "TOSYLATE", "SULFATE",
    "BISULFATE", "ACETATE", "CITRATE", "TARTRATE", "BITARTRATE", "PHOSPHATE",
    "SUCCINATE", "FUMARATE", "HEMIFUMARATE", "LACTATE", "GLUCONATE", "NITRATE",
    "OXALATE", "PAMOATE", "SALICYLATE", "STEARATE", "VALERATE", "PROPIONATE",
    "DIPROPIONATE", "BUTYRATE", "HYCLATE", "XINAFOATE", "TROMETHAMINE", "MEGLUMINE",
    "ASPARTATE", "SACCHARATE", "DECANOATE", "ENANTHATE", "CYPIONATE", "UNDECANOATE",
    "HEMIHYDRATE", "MONOHYDRATE", "DIHYDRATE", "TRIHYDRATE", "SESQUIHYDRATE",
    "HYDRATE", "ANHYDROUS", "MOFETIL", "CATION", "ION", "HYDROXIDE", "IODIDE", "METHYLBROMIDE",
}

def norm_name(s):
    """Uppercase, tidy punctuation, strip trailing salt/hydrate words."""
    if not isinstance(s, str) or not s.strip():
        return None
    s = s.upper().replace(" ", " ")
    s = re.sub(r"\(.*?\)", " ", s)              # drop bracketed notes
    s = re.sub(r"[^A-Z0-9\- ]", " ", s)
    s = re.sub(r"\s+", " ", s).strip(" -")
    words = s.split()
    while len(words) > 1 and words[-1] in SALT_WORDS:
        words.pop()
    s = " ".join(words) or None
    return ALIAS.get(s, s)

# Same substance, different name between sources (international vs US names,
# prodrug/salt pairs). Extend this as you review _unmatched_ddi_names.csv.
ALIAS = {
    "ACETYLSALICYLIC ACID": "ASPIRIN",
    "DIVALPROEX": "VALPROIC ACID",
    "VALPROATE": "VALPROIC ACID",
    "BENZYLPENICILLIN": "PENICILLIN G",
    "PHYLLOQUINONE": "PHYTONADIONE",
    "PARACETAMOL": "ACETAMINOPHEN",
    "SALBUTAMOL": "ALBUTEROL",
    "GLIBENCLAMIDE": "GLYBURIDE",
    "FRUSEMIDE": "FUROSEMIDE",
    "SODIUM VALPROATE": "VALPROIC ACID",
    "BREXIPIPRAZOLE": "BREXPIPRAZOLE",      # typo in HF dataset
}

# DDI rows whose drug_2 was mis-resolved by the dataset's own name lookup
# (e.g. the abbreviation "RAS" became Rasagiline). Found by checking that the
# drug_2 name appears in < 5% of its own sentences; legitimate synonyms
# (aspirin, vitamin K, ...) were taken out of this list by hand.
DDI_MISRESOLVED = {
    "Methamidophos", "Hexaminolevulinate", "Rasagiline", "Fimaporfin",
    "Monomethyl fumarate", "Phentermine", "Synthetic camphor", "Cefaloridine",
    "Drostanolone propionate", "Nordazepam", "Dextropropoxyphene", "Citric acid",
    "Bazlitoran", "Coenzyme A", "Dermatan sulfate", "Ademetionine", "HISTIDINE",
    "Aminohippuric acid", "Quaternium-24", "Trichloroacetaldehyde",
}


# ---------------------------------------------------------------------------
# 1. Drugs@FDA  ->  drug, active_ingredient, drug_ingredient
# ---------------------------------------------------------------------------
prod = pd.read_csv(RAW / "Products.txt", sep="\t", dtype=str, encoding="latin-1")
mstat = pd.read_csv(RAW / "MarketingStatus.txt", sep="\t", dtype=str, encoding="latin-1")
prod = prod.apply(lambda c: c.str.strip())
report["fda_products_raw"] = len(prod)

# MarketingStatusID: 1 Prescription, 2 Over-the-counter, 3 Discontinued,
# 4 None (tentative approval), 5 other. Keep only drugs actually on the market.
STATUS = {"1": "Prescription", "2": "OTC"}
prod = prod.merge(mstat, on=["ApplNo", "ProductNo"], how="left")
prod = prod[prod.MarketingStatusID.isin(STATUS)].copy()
prod["marketing_status"] = prod.MarketingStatusID.map(STATUS)
report["fda_products_marketed"] = len(prod)

# "TABLET, EXTENDED RELEASE;ORAL" -> form / route
fr = prod.Form.str.split(";", n=1, expand=True)
prod["dosage_form"] = fr[0].str.strip()
prod["route"] = fr[1].str.strip() if 1 in fr else None
prod["drug_name"] = prod.DrugName.str.upper().str.replace(r"\s+", " ", regex=True)
prod["strength"] = prod.Strength.str.replace(r"\s+", " ", regex=True)

# One Drug row per (name, form, route, strength): a clinician picks "METFORMIN
# HCL 500MG TABLET", not one of the 40 generic manufacturers' applications.
key = ["drug_name", "dosage_form", "route", "strength"]
prod = prod.sort_values(["ReferenceDrug", "MarketingStatusID"], ascending=[False, True])
drug = (prod.groupby(key, dropna=False)
            .agg(active_ingredient_raw=("ActiveIngredient", "first"),
                 marketing_status=("marketing_status", "first"),
                 is_reference_drug=("ReferenceDrug", lambda x: (x == "1").any()),
                 appl_nos=("ApplNo", lambda x: ";".join(sorted(set(x)))))
            .reset_index())
drug.insert(0, "drug_id", range(1, len(drug) + 1))
report["drug_rows"] = len(drug)

# Explode ingredients; strengths are ';'-separated in the same order.
rows = []
for r in drug.itertuples(index=False):
    ings = [i.strip() for i in str(r.active_ingredient_raw).split(";") if i.strip()]
    strs = [x.strip() for x in str(r.strength).split(";")] if isinstance(r.strength, str) else []
    if len(strs) != len(ings):
        strs = [None] * len(ings)
    for ing, st in zip(ings, strs):
        rows.append((r.drug_id, ing.upper(), norm_name(ing), st))
di = pd.DataFrame(rows, columns=["drug_id", "ingredient_salt_form", "base", "ingredient_strength"])

ai = (pd.DataFrame({"name": sorted(di.base.dropna().unique())}))
ai.insert(0, "ingredient_id", range(1, len(ai) + 1))
base_to_id = dict(zip(ai.name, ai.ingredient_id))
di["ingredient_id"] = di.base.map(base_to_id)
drug_ingredient = (di.drop_duplicates(["drug_id", "ingredient_id"])
                     [["drug_id", "ingredient_id", "ingredient_salt_form", "ingredient_strength"]])
report["active_ingredient_rows"] = len(ai)
report["drug_ingredient_rows"] = len(drug_ingredient)


# ---------------------------------------------------------------------------
# 2. DailyMed DDI  ->  drug_interaction (ingredient level)
# ---------------------------------------------------------------------------
cols = ["drug1_standardized_name", "drug2_standardized_name", "drug1_cid", "drug2_cid",
        "interaction_label", "sentence", "drug1_non_drug_flag", "drug2_non_drug_flag"]
ddi = pd.read_csv(RAW / "ddi" / "ddi_pubchem_resolved_qc_with_atc.csv",
                  usecols=cols, dtype=str, low_memory=False)
report["ddi_rows_raw"] = len(ddi)
ddi = ddi[(ddi.drug1_non_drug_flag != "True") & (ddi.drug2_non_drug_flag != "True")]
bad = ddi.drug2_standardized_name.isin(DDI_MISRESOLVED)
report["ddi_dropped_misresolved"] = int(bad.sum())
ddi = ddi[~bad]

# Resolve each side to FDA ingredient(s). Names like "AMOXICILLIN AND
# CLAVULANATE POTASSIUM" are split. For single names, PubChem CID pools
# spelling variants: if any name for a CID matches, every row with that CID does.
def resolve(name):
    parts = [norm_name(x) for x in re.split(r"\s+AND\s+|\s*/\s*|\s*\+\s*", str(name), flags=re.I)]
    return [p for p in parts if p]

cid_to_id = {}
for side in ("1", "2"):
    for c, n in ddi[[f"drug{side}_cid", f"drug{side}_standardized_name"]].drop_duplicates().itertuples(index=False):
        b = resolve(n)
        if len(b) == 1 and b[0] in base_to_id:
            cid_to_id.setdefault(c, base_to_id[b[0]])

def to_ids(name, cid):
    if cid in cid_to_id:
        return [cid_to_id[cid]]
    ids = [base_to_id.get(b) for b in resolve(name)]
    return ids if ids and all(ids) else []

ddi["i1"] = [to_ids(n, c) for n, c in zip(ddi.drug1_standardized_name, ddi.drug1_cid)]
ddi["i2"] = [to_ids(n, c) for n, c in zip(ddi.drug2_standardized_name, ddi.drug2_cid)]
ddi.loc[ddi.i1.str.len() == 0, "i1"] = None
ddi.loc[ddi.i2.str.len() == 0, "i2"] = None

unmatched = pd.concat([ddi.loc[ddi.i1.isna(), "drug1_standardized_name"],
                       ddi.loc[ddi.i2.isna(), "drug2_standardized_name"]]).value_counts()
unmatched.rename_axis("ddi_name").reset_index(name="rows").to_csv(OUT / "_unmatched_ddi_names.csv", index=False)

ddi = ddi.dropna(subset=["i1", "i2"]).explode("i1").explode("i2")
ddi["i1"] = ddi.i1.astype(int); ddi["i2"] = ddi.i2.astype(int)
ddi = ddi[ddi.i1 != ddi.i2]

# QC 1: label text mentioning the product's own salt ("atorvastatin CALCIUM").
w1 = ddi.drug1_standardized_name.str.upper().str.split()
w2 = ddi.drug2_standardized_name.str.upper().str.split()
self_mention = [set(b) <= set(a) for a, b in zip(w1, w2)]
report["ddi_dropped_self_mention"] = int(sum(self_mention))
ddi = ddi[[not x for x in self_mention]]

# QC 2: pairs that are co-formulated in a marketed FDA product (e.g.
# hydrocodone + acetaminophen) are intended combinations, not alerts.
co = set()
for ids in drug_ingredient.groupby("drug_id").ingredient_id.apply(list):
    co.update((min(a, b), max(a, b)) for a in ids for b in ids if a != b)
pair = list(zip(ddi[["i1", "i2"]].min(axis=1), ddi[["i1", "i2"]].max(axis=1)))
is_co = [p in co for p in pair]
report["ddi_dropped_coformulated"] = int(sum(is_co))
ddi = ddi[[not x for x in is_co]]
report["ddi_rows_matched_both_sides"] = len(ddi)

# Flag sentences that actually name both ingredients - preferred as alert text.
id_to_base = {v: k for k, v in base_to_id.items()}
low = ddi.sentence.fillna("").str.lower()
ddi["names_both"] = [id_to_base[a].lower()[:6] in t and id_to_base[b].lower()[:6] in t
                     for a, b, t in zip(ddi.i1, ddi.i2, low)]

# Label "increase_bleeding_risk" -> effect "bleeding_risk", modifier "increase".
MODS = ("increase_", "decrease_", "avoid_", "risk_")
def split_label(l):
    for m in MODS:
        if l.startswith(m):
            return l[len(m):], m[:-1]
    return l, "unspecified"
ddi[["effect", "modifier"]] = ddi.interaction_label.apply(lambda l: pd.Series(split_label(l)))

# Store each pair once: smaller ingredient_id first.
ddi["ingredient_a_id"] = ddi[["i1", "i2"]].min(axis=1).astype(int)
ddi["ingredient_b_id"] = ddi[["i1", "i2"]].max(axis=1).astype(int)

def summarise(g):
    mods = Counter(g.modifier)
    direction = next((m for m, _ in mods.most_common() if m in ("increase", "decrease")), "unspecified")
    s = g.loc[g.names_both, "sentence"].dropna()
    if s.empty:
        s = g.sentence.dropna()
    return pd.Series({
        "direction": direction,
        "label_says_avoid": "avoid" in mods,
        "evidence_count": len(g),
        "sentence_names_both": bool(g.names_both.any()),
        "example_sentence": s.loc[s.str.len().idxmin()] if len(s) else None,
    })

inter = (ddi.groupby(["ingredient_a_id", "ingredient_b_id", "effect"])
            .apply(summarise, include_groups=False).reset_index())
inter.insert(0, "interaction_id", range(1, len(inter) + 1))
report["drug_interaction_rows"] = len(inter)
report["interaction_rows_sentence_names_both"] = int(inter.sentence_names_both.sum())
report["ingredient_pairs_with_interaction"] = int(inter[["ingredient_a_id", "ingredient_b_id"]].drop_duplicates().shape[0])


# ---------------------------------------------------------------------------
# 3. Kaggle medicine recommendation  ->  drug_indication (enrichment only)
# Drug names are Indian brands glued together ("A CN Gel 20gmA CN Soap 75gm"),
# so we match FDA ingredient names that appear in the Description text.
# ---------------------------------------------------------------------------
kg = pd.read_excel(RAW / "med" / "Medicine_description.xlsx", dtype=str)
report["kaggle_rows_raw"] = len(kg)
kg = kg.dropna(subset=["Description"]).drop_duplicates()
names = sorted((n for n in base_to_id if len(n) >= 5), key=len, reverse=True)
pat = re.compile(r"\b(" + "|".join(map(re.escape, names)) + r")\b")
hits = []
for r in kg.itertuples(index=False):
    for m in set(pat.findall(f"{r.Drug_Name} {r.Description}".upper())):
        hits.append((base_to_id[m], r.Reason.strip(), r.Description.strip()))
ind = pd.DataFrame(hits, columns=["ingredient_id", "indication", "description"])
ind["source"] = "kaggle"
report["kaggle_rows_matched"] = sum(
    1 for r in kg.itertuples(index=False) if pat.search(f"{r.Drug_Name} {r.Description}".upper()))


# ---------------------------------------------------------------------------
# 4. Hugging Face medical medicine dataset [5]
#    -> side_effect, has_side_effect, plus uses -> ingredient_indication
#       and description -> active_ingredient.description
# ---------------------------------------------------------------------------
def load_jsonl(path):
    """One record is malformed upstream (id 280: unescaped quotes around "Off");
    repair it in memory instead of editing the source file."""
    recs, repaired = [], 0
    for line in open(path, encoding="utf-8"):
        if not line.strip():
            continue
        try:
            recs.append(json.loads(line))
        except json.JSONDecodeError:
            recs.append(json.loads(re.sub(r'""([^"]+)"([^",\]]*)"', r'"\\"\1\\"\2"', line)))
            repaired += 1
    return pd.DataFrame(recs), repaired

# Side-effect wording varies ("Allergic reactions" / "Allergy", "Low blood sugar"
# / "Hypoglycemia"). Map to one clinical term, matching the effect names used
# in drug_interaction where they overlap (hypoglycemia, bradycardia, ...).
SE_SYNONYM = {
    "allergic reactions": "allergic reaction", "allergy": "allergic reaction",
    "hypersensitivity": "allergic reaction",
    "skin rash": "rash", "allergic rash": "rash",
    "low blood sugar": "hypoglycemia", "high blood pressure": "hypertension",
    "low blood pressure": "hypotension", "high potassium": "hyperkalemia",
    "low potassium": "hypokalemia", "low magnesium": "hypomagnesemia",
    "magnesium deficiency": "hypomagnesemia",
    "slow heart rate": "bradycardia", "low heart rate": "bradycardia",
    "increased heart rate": "tachycardia", "heart palpitations": "palpitations",
    "arrhythmias": "arrhythmia",
    "liver toxicity": "hepatotoxicity", "liver damage": "hepatotoxicity",
    "hepatic injury": "hepatotoxicity", "liver dysfunction": "hepatic dysfunction",
    "liver enzyme elevation": "elevated liver enzymes",
    "increased liver enzymes": "elevated liver enzymes",
    "kidney toxicity": "nephrotoxicity", "kidney issues": "kidney impairment",
    "seizures": "seizure", "convulsions": "seizure", "tremors": "tremor",
    "somnolence": "drowsiness", "memory problems": "memory impairment",
    "taste changes": "taste disturbance", "metallic taste": "taste disturbance",
    "vision problems": "vision changes",
    "muscle aches": "muscle pain", "stomach pain": "abdominal pain",
    "stomach cramps": "abdominal cramping", "abdominal cramps": "abdominal cramping",
    "cramping": "abdominal cramping",
    "stomach upset": "upset stomach", "gi upset": "upset stomach",
    "stomach discomfort": "upset stomach", "digestive discomfort": "upset stomach",
    "digestive issues": "upset stomach", "gas": "flatulence",
    "stomach ulcers": "peptic ulcer", "increased risk of ulcers": "peptic ulcer",
    "stomach bleeding": "gi bleeding",
    "infections": "infection", "increased infection risk": "infection",
    "urinary tract infections": "urinary tract infection",
    "yeast infections": "yeast infection",
    "injection site reactions": "injection site reaction",
    "injection site irritation": "injection site reaction",
    "injection site pain": "injection site reaction",
    "blood clots": "blood clot", "cold hands and feet": "cold extremities",
    "swelling in ankles": "edema", "leg swelling": "edema", "fluid retention": "edema",
    "tendon rupture risk": "tendon rupture", "dependency risk": "dependency",
    "next-day drowsiness": "daytime drowsiness", "morning hangover": "daytime drowsiness",
    "daytime fatigue": "fatigue", "morning fatigue": "fatigue",
}
QUAL_NOTE = re.compile(r"\s*\((rare|long-term|at high doses|with tyramine|g6pd deficiency)\)|\s+if overdosed$")
def norm_se(x):
    x = re.sub(r"\s+", " ", str(x)).strip().strip(".").lower()
    x = QUAL_NOTE.sub("", x).strip()
    return SE_SYNONYM.get(x, x) or None

# Trailing product qualifiers in names ("Levodopa/Carbidopa Extended-Release").
QUALIFIER = re.compile(r"\b(EXTENDED|CONTROLLED|DELAYED|IMMEDIATE)-?RELEASE\b|\bINTESTINAL GEL\b|\bXR\b|\bER\b|\bSR\b", re.I)

hf_files = sorted((RAW / "hf").glob("*.jsonl")) if (RAW / "hf").exists() else []
if hf_files:
    hf, repaired = load_jsonl(hf_files[0])
    report["hf_rows_raw"] = len(hf)
    report["hf_rows_repaired"] = repaired
    hf["key"] = hf.medicine_name.str.strip().str.lower()
    report["hf_unique_medicines"] = int(hf.key.nunique())     # heavy copy-duplication upstream

    # Resolve names; split combos on "/" or "-" only if every part is an FDA ingredient.
    HF_NAME_FIX = {"augmentin": "Amoxicillin/Clavulanate", "risperidone consta": "Risperidone"}
    def hf_ids(name):
        name = HF_NAME_FIX.get(name.strip().lower(), name)
        name = QUALIFIER.sub("", name)
        whole = base_to_id.get(norm_name(name))
        if whole:
            return [whole]
        for sep in (r"\s*[/-]\s*", r"\s+"):          # "A/B", "A-B", then "A B"
            parts = [base_to_id.get(norm_name(x)) for x in re.split(sep, name.strip())]
            if len(parts) > 1 and all(parts):
                return parts
        return []
    hf["ids"] = hf.medicine_name.map(hf_ids)
    hf["n_ids"] = hf.ids.str.len()
    unmatched_hf = sorted(hf.loc[hf.n_ids == 0, "medicine_name"].unique())
    pd.Series(unmatched_hf, name="medicine_name").to_csv(OUT / "_unmatched_hf_names.csv", index=False)
    report["hf_medicines_matched_single"] = int(hf.loc[hf.n_ids == 1, "key"].nunique())
    report["hf_medicines_matched_combo"] = int(hf.loc[hf.n_ids > 1, "key"].nunique())
    report["hf_medicines_unmatched"] = len(unmatched_hf)

    # Side effects / uses of a combination product can't be pinned on one
    # ingredient, so only single-ingredient medicines feed these tables.
    single = hf[hf.n_ids == 1].copy()
    single["ingredient_id"] = single.ids.str[0]

    hs = (single[["ingredient_id", "side_effects"]].explode("side_effects")
            .assign(side_effect=lambda d: d.side_effects.map(norm_se))
            .dropna(subset=["side_effect"])
            .drop_duplicates(["ingredient_id", "side_effect"]))
    se = pd.DataFrame({"name": sorted(hs.side_effect.unique())})
    se.insert(0, "side_effect_id", range(1, len(se) + 1))
    hs["side_effect_id"] = hs.side_effect.map(dict(zip(se.name, se.side_effect_id)))
    se.to_csv(OUT / "side_effect.csv", index=False)
    hs[["ingredient_id", "side_effect_id"]].to_csv(OUT / "has_side_effect.csv", index=False)
    report["side_effect_rows"] = len(se)
    report["has_side_effect_rows"] = len(hs)
    report["ingredients_with_side_effects"] = int(hs.ingredient_id.nunique())

    uses = (single[["ingredient_id", "uses"]].explode("uses").dropna()
              .assign(indication=lambda d: d.uses.str.strip(), description=None, source="huggingface"))
    ind = pd.concat([ind, uses[["ingredient_id", "indication", "description", "source"]]])

    desc = single.drop_duplicates("ingredient_id").set_index("ingredient_id").description
    ai["description"] = ai.ingredient_id.map(desc)
    report["ingredients_with_description"] = int(ai.description.notna().sum())
else:
    ai["description"] = None

ind = ind[ind.indication.str.len() > 0]
ind = (ind
         .assign(_k=lambda d: d.indication.str.lower())
         .drop_duplicates(["ingredient_id", "_k"]).drop(columns="_k"))
report["ingredient_indication_rows"] = len(ind)


# ---------------------------------------------------------------------------
# Write
# ---------------------------------------------------------------------------
drug[["drug_id", "drug_name", "dosage_form", "route", "strength",
      "marketing_status", "is_reference_drug", "appl_nos"]].to_csv(OUT / "drug.csv", index=False)
ai.to_csv(OUT / "active_ingredient.csv", index=False)
drug_ingredient.to_csv(OUT / "drug_ingredient.csv", index=False)
inter.to_csv(OUT / "drug_interaction.csv", index=False)
ind[["ingredient_id", "indication", "description", "source"]].to_csv(OUT / "ingredient_indication.csv", index=False)
(OUT / "_report.json").write_text(json.dumps(report, indent=2))
print(json.dumps(report, indent=2))
