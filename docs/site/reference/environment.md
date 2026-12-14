# Environment variables

`DV_ENGINE`
: Choose the solving engine: `cdcl` or `bitblast`. Unset means automatic.
  The `--engine` option does the same thing. See {doc}`../concepts/engines`.
  It also sets the engine of a problem handle (Verilator's built-in solver),
  except that a problem with soft constraints, `dist`, `solve ... before`,
  state or `randc` variables stays on `cdcl`.

`DV_CHECK_MODEL`
: `1` turns the model check on, `0` turns it off. Unset, it is on, except in
  `--mode=verilator`. See {doc}`../guides/smt2-solver`.

`DV_LOG`
: Turn on `dv-solve-smt2`'s warnings and diagnostics. A value containing `/`
  or `.` is a file to append them to (use this under yosys-smtbmc, which reads
  standard error as part of the response stream); any other value, such as
  `1`, prints them to standard error. Unset, they are not printed.

`DV_WIDE_CDCL`
: How `dv-solve-smt2` routes a problem whose only reason to leave the CDCL
  engine is a bit-vector wider than 64 bits (see
  {ref}`wide bit-vectors <smt2-wide>`). Unset, CDCL tries it first with a short
  work budget and the bit-blaster takes over if CDCL stalls. `0` sends such
  problems straight to the bit-blaster (the behaviour before wide-variable
  support); `1` tries CDCL first even above `DV_WIDE_SPLIT_BITS`. Ignored when
  `DV_ENGINE` or `--engine` picks an engine.

`DV_WIDE_SPLIT_BITS`
: The size limit for trying CDCL first on a wide problem: the total declared
  width, in bits, of variables wider than 128 bits. Above it the problem goes
  straight to the bit-blaster. Default `1048576`.

Only the variables on this page are supported. dv-solve reads others for
internal testing and diagnosis; they can change or disappear without notice.
