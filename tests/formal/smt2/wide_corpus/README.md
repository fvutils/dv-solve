# Wide-variable corpus

Checked by `tests/formal/test_wide_corpus.py` (see its docstring); written by
`tests/formal/gen_wide_corpus.py`.

- `sNN_<shape>_{sat,unsat}.smt2`: shape SNN from the survey of real
  SystemVerilog constraints on >64-bit variables
  (`docs/design/wide_vars_corpus.md`, section 2), at 128 or 256 bits.
  Shapes covered: S1 S2 S3 S5 S6 S7 S8 S9 S10 S13 S14 S17.
- `fuzz_wNNN_{sat,unsat}.smt2`: the 91 wrap-around add/sub problems (seeds
  1..300 of `tests/formal/fuzz_wide_cdcl.py`) on which CDCL answered unknown.
- `cdcl_unknown.txt`: files CDCL may answer unknown on (xfail). Remove a line
  when CDCL answers the file.

The suffix is the expected answer, checked against z3 and the bit-blaster.
