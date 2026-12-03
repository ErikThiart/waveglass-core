# Research paper

`paper.md` is the source. `make` turns it into `paper.tex` and `paper.pdf` (pandoc and LuaLaTeX). `zenodo.json` holds the deposit metadata (Zenodo legacy deposit format).

Every number in the paper comes from `../research/log.md`. If the log changes, update the paper from it, not the other way round.

## Before uploading to Zenodo

- Add an affiliation to `zenodo.json` if you want one (the ORCID is already in).
- Rebuild with `make` and check the PDF.
- Published on Zenodo on 3 December 2026: https://doi.org/10.5281/zenodo.24787758. A new version goes up as a new version of that record.
