# FRTEngine2

C++ style: [Docs/CodeStyle.md](Docs/CodeStyle.md). Layout is clang-format 19.1.5 (`.clang-format`) plus a few rules of
`Tools/Lint/Style.py`; type names follow `[Family_]Name[_Kind]` (`Health_D`, `Renderer_I`, `Comp_Health`), variables the
`g`/`k`/`b`/`h` markers. Write new code that way even beside legacy names (`SFoo`, `CBar`, `EBaz`), which wait for one
rename pass.

A hook in `.claude/settings.json` lays out the changed lines of each C++ file you edit and says which lines moved: read
the file again before editing those lines. The pre-commit hook lays out staged files, whole, and refuses new names
that break the rules; where it is off (`git config core.hooksPath` prints nothing), run `FRT.bat style --staged --fix`
before a commit; `FRT.bat style` checks the working tree (`--fix` lays it out).
