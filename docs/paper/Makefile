# Builds paper.tex and paper.pdf from paper.md (the source of truth).
# Needs pandoc and LuaLaTeX (TeX Live with texlive-luatex and the TeX Gyre fonts).

all: paper.pdf

paper.tex: paper.md
	pandoc paper.md -s -o paper.tex

paper.pdf: paper.tex
	lualatex -interaction=nonstopmode paper.tex
	lualatex -interaction=nonstopmode paper.tex

clean:
	rm -f paper.aux paper.log paper.out paper.toc

.PHONY: all clean
