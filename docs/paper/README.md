# Research paper

`paper.md` is the source. `make` turns it into `paper.tex` and `paper.pdf` (pandoc and LuaLaTeX). `zenodo.json` holds the deposit metadata (Zenodo legacy deposit format).

Every number in the paper comes from `../research/log.md`. If the log changes, update the paper from it, not the other way round.

## Before uploading to Zenodo

- Add an affiliation to `zenodo.json` if you want one (the ORCID is already in).
- Add the public repository URL under "Software and data availability" in `paper.md`, and as a related identifier in `zenodo.json` (`"related_identifiers": [{"identifier": "https://github.com/...", "relation": "isSupplementTo", "resource_type": "software"}]`).
- Rebuild with `make` and check the PDF.
