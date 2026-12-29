# Project origins

[QBE](https://c9x.me/compile/) by Quentin Carbonneaux inspired the goal of a compact, readable compiler backend. Both projects use typed text, named blocks and familiar compiler techniques such as SSA construction and constant folding. Both use `$`, `%` and `@` to distinguish symbols, locals and labels.

LCB has its own [IR grammar](IR.md), [C builder](../src/build.h) and [machine IR](../src/codegen/mir.h). A frontend can bypass text entirely. The [pipeline](ARCHITECTURE.md) can write object bytes directly and pass them to the built-in linker. Building or running LCB does not require QBE. QBE IL and LCB IR are different input languages.

## Source comparison for v0.1.0

The comparison used [the source snapshot](https://github.com/Xenely14/LCB/tree/5dc436081c9f6a554faec58b608ed00d240dae1d) and the available earlier development history. The reference set covered the four [official QBE archives](https://c9x.me/compile/releases.html) from 1.0 through 1.3. Each archive matched its published SHA-256 value.

- **Whole files.** No byte-identical file from those archives was found in the checked Git history.
- **C sources and headers.** The review covered 151 files in the snapshot, including tests and examples, and 1,843 distinct C source and header versions across the available history. After removing comments and whitespace, all shared sequences of 25 consecutive lexical tokens came from standard header includes or register lists. The longest exact match in the snapshot was 49 tokens of RISC-V register names and punctuation.
- **Renamed code.** A second pass replaced identifiers and literals with generic tokens. The longest structural match paired an integer constant table with a list of instruction names. Other matches included repeated enum entries, switch cases and loops. Manual inspection found no shared implementation in these matches.
- **Other files.** Comparisons of IR examples, tests, scripts, documentation and C comments found no substantial matching passages.

The 25-token window is a review aid. Short snippets, heavily rewritten code, unpublished revisions and third-party forks can escape this comparison. The results describe the sources inspected and cannot prove independent authorship.

LCB is distributed under [MIT](../LICENSE). The QBE archives include their own MIT notice. Any future import of QBE source should retain the corresponding notice and record the revision and files here.
