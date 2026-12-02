# Research paper

`paper.md` is the source. `make` turns it into `paper.tex` and `paper.pdf` (pandoc and LuaLaTeX). `zenodo.json` holds the deposit metadata (Zenodo legacy deposit format).

Every number in the paper comes from `../research/log.md`. If the log changes, update the paper from it, not the other way round.

## Before uploading to Zenodo

- Add an ORCID to `zenodo.json` (`"orcid": "..."` under the creator) if you have one, and an affiliation if you want one.
- Add the public repository URL under "Software and data availability" in `paper.md`, and as a related identifier in `zenodo.json` (`"related_identifiers": [{"identifier": "https://github.com/...", "relation": "isSupplementTo", "resource_type": "software"}]`).
- Confirm the receiver's brand (RSP1 or clone) if you can; the paper says it is unconfirmed.
- Rebuild with `make` and check the PDF.
