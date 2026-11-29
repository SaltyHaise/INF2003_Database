# Drug reference data pipeline (INF2003 G61)

This pipeline turns the four raw public datasets into one clean CSV per table. It is the data-cleaning code behind report section 2.2 and references [2]–[5]. Raw and output data are not in this repository.

## Inputs

Put these files in `<raw_dir>`. Keep the names and subfolders shown here.

| File in `<raw_dir>` | Source (report reference) |
|---|---|
| `Products.txt`, `MarketingStatus.txt` | [Drugs@FDA data files [2]](https://www.fda.gov/drugs/drug-approvals-and-databases/drugsfda-data-files) |
| `med/Medicine_description.xlsx` | [Kaggle: Medicine recommendation [3]](https://www.kaggle.com/datasets/saratchendra/medicine-recommendation) |
| `ddi/ddi_pubchem_resolved_qc_with_atc.csv` | [Zenodo: DailyMed drug–drug interaction dataset, v2 [4]](https://doi.org/10.5281/zenodo.21597970) |
| `hf/medical_medicine_dataset.jsonl` | [Hugging Face: Medical medicine dataset [5]](https://huggingface.co/datasets/darkknight25/medical_medicine_dataset) |

## Run

Use Python 3 with `pandas` and `openpyxl`. The script calls `pandas.read_excel` to read the Excel workbook; `openpyxl` is needed for this `.xlsx` file.

From this folder, run:

```sh
python3 process.py <raw_dir> <out_dir>
```

The script creates `<out_dir>` and writes the table CSV files, unmatched-name CSV files and `_report.json` there. Keep both directories outside this repository. Do not commit raw or output data.

## Counts from the last run (21 Oct 2026)

These counts copy all entries in that run's `_report.json`. They document the run; the dataset itself is not included.

| Count | Value |
|---|---:|
| FDA products in raw input | 51,779 |
| Marketed FDA products | 26,813 |
| Drug products | 9,994 |
| Active ingredients | 2,008 |
| Drug–ingredient links | 12,116 |
| Drug–drug interaction source rows | 399,021 |
| Interaction rows dropped for incorrect name resolution | 39,393 |
| Interaction rows dropped for self-mentions | 3,578 |
| Interaction rows dropped for ingredients in the same product | 19,285 |
| Interaction rows with both ingredients matched, after checks | 213,123 |
| Drug interaction rows in output | 6,684 |
| Output interaction rows whose example sentence names both ingredients | 3,909 |
| Ingredient pairs with an interaction | 5,256 |
| Kaggle source rows | 22,481 |
| Kaggle rows matched to ingredients | 188 |
| Hugging Face source rows | 700 |
| Hugging Face rows repaired | 1 |
| Unique Hugging Face medicines | 382 |
| Hugging Face medicines matched to one ingredient | 305 |
| Hugging Face medicines matched to multiple ingredients | 23 |
| Unmatched Hugging Face medicines | 54 |
| Side effects | 202 |
| Ingredient–side-effect links | 941 |
| Ingredients with side effects | 301 |
| Ingredients with descriptions | 301 |
| Ingredient indication rows | 1,018 |

## From this output to the setup scripts

The setup scripts use a later, reduced model. This folder does not contain the code for that later step:

- The 9,994 pipeline products were merged into 2,202 generic drugs. Drug–ingredient links fell from 12,116 to 2,697.
- Drug–disease links were reduced by manual review to 481 links over 73 diseases. The pipeline output has 1,018 `ingredient_indication` rows.

[`postgres_schema.sql`](postgres_schema.sql) and [`mariadb_schema.sql`](mariadb_schema.sql) contain the pipeline's original table layout, including `drug_interaction` and `ingredient_indication`. They are not the current setup schema. Use the [setup instructions](../README.md) for the app's database.
