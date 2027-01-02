/*
 * dv_solve.h -- the public C API of dv-solve.
 *
 * This header declares everything a C program needs to build a constraint
 * problem, solve it and read the solution. It is installed as
 * <dv_solve/dv_solve.h>. The problem-building half is in dvs_writer.h, which
 * this header includes and which can be used alone. The other headers
 * installed beside them are internal: they may change or disappear in any
 * release.
 *
 * A problem is built with a dvs_builder_t, finalized into a dvs_problem_t,
 * and compiled into a dvs_ctx_t, which solves it:
 *
 *     dvs_builder_t *b = dvs_builder_create(0, NULL);
 *     dvs_builder_add_var(b, 0, 8, 0, 0, 255);
 *     dvs_builder_add_constraint(b, dvs_builder_expr_binary(b, DVS_BIN_GT,
 *         dvs_builder_expr_var(b, 0), dvs_builder_expr_const(b, 10, 1)));
 *     size_t sz;
 *     dvs_problem_t *p = dvs_builder_finalize(b, &sz);
 *
 *     dvs_ctx_t *ctx = dvs_solver_new(NULL);
 *     if (dvs_solver_compile(ctx, p) == 0 &&
 *         dvs_solver_solve(ctx, NULL) == DVS_SOLVE_OK)
 *         printf("%lld\n", (long long)dvs_solver_get_value(ctx, 0));
 *
 *     dvs_solver_free(ctx);
 *     dvs_builder_free_problem(b, p, sz);
 *     dvs_builder_destroy(b);
 *
 * The context takes its memory from an allocator and grows as the problem
 * needs. dvs_solver_create() instead places it in a buffer you supply, for
 * platforms that must bound or place memory themselves.
 */
#ifndef DV_SOLVE_H
#define DV_SOLVE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "dvs_api.h"
#include "dvs_writer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* Types                                                               */
/* ------------------------------------------------------------------ */

/** A solver context holding one compiled problem; see dvs_solver_create(). */
typedef struct dvs_ctx_s dvs_ctx_t;

/** Supplies the solver context's working memory; see dvs_block_alloc_create(). */
typedef struct dvs_block_alloc_s dvs_block_alloc_t;

/** DVS_MAX_WIDTH of the loaded library, for bindings that can't read the
 *  header. */
DVS_API uint32_t dvs_max_width(void);

/** The result of dvs_solver_solve(). */
typedef enum {
    DVS_SOLVE_OK      = 0,  /* a solution was found                        */
    DVS_SOLVE_UNSAT   = 1,  /* no solution exists                          */
    DVS_SOLVE_TIMEOUT = 2,  /* the search gave up; a solution may or may not
                             * exist                                        */
} dvs_result_t;

/** Options for dvs_solver_solve(). Zero-initialize, then set what you need;
 *  a zero field takes its default. */
typedef struct {
    uint64_t seed;            /* selects which solution is returned; the same
                               * seed gives the same solution. 0 continues
                               * from the context's current random state    */
    uint32_t max_conflicts;   /* conflicts per restart; 0 = no limit        */
    uint32_t max_restarts;    /* restarts in total; 0 = no limit            */
    uint8_t  use_phase_save;  /* search tuning; leave 0                     */
    uint8_t  use_lcg;         /* search tuning; leave 0                     */
    uint8_t  fair_pick;       /* 1: break decision ties at random, giving
                               * evenly spread solutions (use this for
                               * constrained-random stimulus); 0: fastest   */
    uint8_t  seq_pick;        /* with fair_pick: 1 draws variables one at a
                               * time (the search order), 0 draws them
                               * uniformly over solutions where it can.
                               * Set it for a solve-order (solve x before y) */
    uint32_t max_shave_iters; /* search tuning; leave 0                     */
    uint32_t time_limit_ms;   /* work budget for this solve, in ms of the
                               * reference machine (52600 propagator firings
                               * each); 0 = the default. Not a clock: where a
                               * solve stops never depends on the machine   */
    uint8_t  canonical;       /* 1: the values depend only on the
                               * constraints, the pinned values and the
                               * seed, never on what earlier solves learnt
                               * (a fixed variable order, per-variable
                               * candidate draws; clauses only reject)      */
} dvs_solve_opts_t;

/* dvs_solver_compile() return codes. A positive value is the number of
 * constraints that could not be compiled. */
#define DVS_COMPILE_OK                  0
#define DVS_COMPILE_NOMEM             (-1)  /* the context buffer is too small */
#define DVS_COMPILE_UNSAT             (-2)  /* no solution exists              */
#define DVS_COMPILE_UNSUPPORTED_WIDTH (-3)  /* a variable is wider than 64 bits,
                                             * an expression wider than
                                             * DVS_MAX_WIDTH bits or nested
                                             * too deeply, or
                                             * an all-different over a
                                             * variable wider than 64 bits   */
#define DVS_COMPILE_BAD_VAR           (-4)  /* variable ids are not 0..n-1, each
                                             * declared once, or an expression
                                             * names an undeclared variable  */
#define DVS_COMPILE_ARRAYS            (-5)  /* the problem has arrays: only a
                                             * handle solves it
                                             * (dvs_randomize_arrays)        */
#define DVS_COMPILE_DIST_RAND         (-6)  /* a distribution's guard, bounds
                                             * or weights read a variable
                                             * that cannot be solved before
                                             * the distribution's own
                                             * (dvs_builder_add_dist_ex)     */
#define DVS_COMPILE_ADD_UNSUPPORTED   (-7)  /* dvs_solver_add_constraint():
                                             * the problem has a distribution
                                             * with expressions, or one on a
                                             * variable whose compiled
                                             * distribution has them        */

/* ------------------------------------------------------------------ */
/* Solving                                                             */
/* ------------------------------------------------------------------ */

/**
 * Create the allocator that supplies a solver context's working memory.
 *
 * @param alloc       Allocator, or NULL for malloc.
 * @param block_size  Size of each block; 1 MiB is a good default.
 */
DVS_API dvs_block_alloc_t *dvs_block_alloc_create(dvs_alloc_t *alloc,
                                                  size_t block_size);

/** Free a block allocator. Destroy every context using it first. */
DVS_API void dvs_block_alloc_destroy(dvs_block_alloc_t *ba);

/**
 * Create a solver context. Its memory comes from `alloc` and grows with
 * the problem; there is no size to choose.
 *
 * @param alloc  Allocator, or NULL for malloc. It must outlive the context.
 * @return  The context, or NULL when memory runs out. Release it with
 *          dvs_solver_free().
 */
DVS_API dvs_ctx_t *dvs_solver_new(dvs_alloc_t *alloc);

/** Release a context made by dvs_solver_new(), and all its memory. */
DVS_API void dvs_solver_free(dvs_ctx_t *ctx);

/**
 * Create a solver context inside a buffer you supply: the embedded option,
 * for when memory must be bounded or placed. Prefer dvs_solver_new().
 *
 * @param static_buf   Memory for the context, aligned as malloc() aligns. It
 *                     must stay valid until dvs_solver_destroy().
 * @param static_size  Its size, at least 64 KiB.
 * @param block_alloc  With a block allocator, the context grows past
 *                     static_buf through the allocator behind it. NULL keeps
 *                     it inside static_buf (the context still mallocs a
 *                     little for its search trail): a problem that does not
 *                     fit makes dvs_solver_compile() return DVS_COMPILE_NOMEM.
 * @return  The context (at static_buf), or NULL if static_size is too small.
 */
DVS_API dvs_ctx_t *dvs_solver_create(void *static_buf, size_t static_size,
                                     dvs_block_alloc_t *block_alloc);

/** Release the memory of a context made by dvs_solver_create(). static_buf
 *  itself is yours to free. */
DVS_API void dvs_solver_destroy(dvs_ctx_t *ctx);

/** The engines a context solves on (dvs_solver_set_engine). */
enum {
    DVS_ENGINE_AUTO     = 0,   /* the context chooses (dvs_solver_compile) */
    DVS_ENGINE_CDCL     = 1,
    DVS_ENGINE_BITBLAST = 2
};

/**
 * Fix the engine before dvs_solver_compile(); for tests and benchmarks; a
 * caller need not choose. A context from dvs_solver_new() starts at AUTO,
 * one from dvs_solver_create() at CDCL (bit-blast's memory is not bounded).
 *
 * Under AUTO the context solves on CDCL, and moves to bit-blast when CDCL
 * cannot compile the problem whole (wide multiply/divide, for instance) or
 * when a CDCL search gives up (not one with its own time_limit_ms: bit-blast
 * has no budget to keep it to). A problem with STATE or RANDC variables, solve order, soft
 * constraints or a dist stays on CDCL: bit-blast has no pins, value
 * exclusion, order or weights. Pins, exclusion, checkpoints, incremental
 * adds, optimization and cost guidance are CDCL's: calling one moves the
 * context back to CDCL for good, or fails (-1) when CDCL could not compile
 * the problem whole.
 *
 * @return  0; -1 if the context has compiled already or `engine` is unknown.
 */
int dvs_solver_set_engine(dvs_ctx_t *ctx, int engine);

/** The engine the context solves on now: CDCL or BITBLAST once compiled,
 *  else its preference. */
int dvs_solver_engine(const dvs_ctx_t *ctx);

/**
 * Compile problem `p` into the context. The context reads `p` only during
 * the call: afterwards `p` may be freed, reused or moved.
 *
 * @return  DVS_COMPILE_OK; DVS_COMPILE_UNSAT if no solution exists;
 *          DVS_COMPILE_NOMEM, DVS_COMPILE_UNSUPPORTED_WIDTH or
 *          DVS_COMPILE_BAD_VAR on failure; or a positive count of
 *          constraints that could not be compiled. A solve after a positive
 *          return would ignore those constraints, so treat it as an error.
 *          Under AUTO a problem CDCL cannot compile whole goes to bit-blast
 *          and returns DVS_COMPILE_OK, unless it needs CDCL
 *          (dvs_solver_set_engine).
 */
DVS_API int dvs_solver_compile(dvs_ctx_t *ctx, dvs_problem_t *p);

/**
 * Search for a solution.
 *
 * @param opts  Options, or NULL for the defaults.
 */
DVS_API dvs_result_t dvs_solver_solve(dvs_ctx_t *ctx, const dvs_solve_opts_t *opts);

/** The value of variable `var_id` in the solution. Valid after
 *  dvs_solver_solve() returns DVS_SOLVE_OK. */
DVS_API int64_t dvs_solver_get_value(const dvs_ctx_t *ctx, uint32_t var_id);

/** The value of variable `var_id` as its raw bit pattern in little-endian
 *  64-bit words (no sign extension past the variable's width): limbs[0]
 *  holds bits 0..63. Fills all `n_limbs` words (zero above the value).
 *  Use it for a variable wider than 64 bits; dvs_solver_get_value() gives
 *  only its low 64 bits. Returns 0, or -1 for a bad argument. */
DVS_API int dvs_solver_get_value_wide(const dvs_ctx_t *ctx, uint32_t var_id,
                                      uint64_t *limbs, uint32_t n_limbs);

/** The values of `n` variables: out[i] receives the value of var_ids[i]. */
DVS_API void dvs_solver_get_values(const dvs_ctx_t *ctx, uint32_t n,
                                   const uint32_t *var_ids, int64_t *out);

/** Clear the previous solution so dvs_solver_solve() can run again. Call it
 *  before every solve after the first; it also removes pins. */
DVS_API void dvs_solver_reset(dvs_ctx_t *ctx);

/**
 * Fix variable `var_id` to `value` for the following solves, until
 * dvs_solver_reset() (SV rand_mode(0), or a state variable). The pin is
 * hard: soft constraints give way to it.
 *
 * @return  0, or -1 if the value contradicts the constraints. With soft
 *          constraints a contradiction is left to the solve, which relaxes
 *          them and is DVS_SOLVE_UNSAT if that is not enough.
 */
DVS_API int dvs_solver_pin_var(dvs_ctx_t *ctx, uint32_t var_id, int64_t value);

/**
 * Remove `value` from the values variable `var_id` may take. Unlike a pin,
 * this lasts across dvs_solver_reset(); excluding each solution in turn
 * gives SV randc behaviour.
 *
 * @return  0, or -1 if no value would remain.
 */
DVS_API int dvs_solver_exclude_value(dvs_ctx_t *ctx, uint32_t var_id, int64_t value);

/**
 * Add the constraints of problem `p` to an already compiled context. As with
 * dvs_solver_compile(), `p` is read only during the call.
 *
 * Variables `p` declares are new, numbered from dvs_solver_n_vars(): the
 * compile may have made variables of its own after the ones its problem
 * declared. `p` may also name, or re-declare at the same width, variables
 * the problem declared before; re-declaring any other id is
 * DVS_COMPILE_BAD_VAR.
 *
 * Soft constraints of `p` keep their priority and are ranked with those of
 * the compile and of earlier adds; its distributions are drawn as compiled
 * ones (of several on one variable, the first added wins). A restore of a
 * checkpoint taken before the add removes both.
 *
 * @return  The same codes as dvs_solver_compile(), or
 *          DVS_COMPILE_ADD_UNSUPPORTED. `p` may name variables the context
 *          already has without declaring them.
 */
DVS_API int dvs_solver_add_constraint(dvs_ctx_t *ctx, dvs_problem_t *p);

/**
 * dvs_solver_add_constraint(), every constraint of `p` gated by `guard`, a
 * 0/1 variable the context already has: each holds when `guard` is 1, and
 * none when it is 0 (docs/design/scenario-shapes-design.md 4.1). A
 * constraint that cannot hold makes `guard` 0, not the problem unsat.
 *
 * The variables `p` declares make a GROUP whose presence is `guard`. A
 * member is a search decision only once `guard` is 1; when `guard` is 0 it
 * is fixed to its lower bound and is never a decision. A presence variable
 * the search decides is tried 0 first, so a group nothing requires ends
 * absent. Constrain a member only through guarded adds of its group: an
 * unguarded constraint over one still holds when the group is absent.
 *
 * @return as dvs_solver_add_constraint(); DVS_COMPILE_ADD_UNSUPPORTED also
 *         when `p` has soft constraints, distributions or all-different
 *         constraints, and DVS_COMPILE_BAD_VAR when `guard` is not a
 *         variable of the context whose domain lies in [0, 1].
 */
DVS_API int dvs_solver_add_constraint_guarded(dvs_ctx_t *ctx, dvs_problem_t *p,
                                              uint32_t guard);

/**
 * Mark the 0/1 variable `var` to be decided before every unmarked one, and
 * tried 0 first, as a group's presence is. Among the marked ones the usual
 * order holds. A restore of a checkpoint from before `var` was declared
 * drops the mark. For a literal that relaxes a constraint, such as the grow
 * literal of a demand (dv_solve.arrange): it is 1 in a solution only when
 * the decisions before it cannot make it 0.
 *
 * @return  0, DVS_COMPILE_BAD_VAR if `var` is not a variable of the context
 *          whose domain lies in [0, 1], or DVS_COMPILE_NOMEM.
 */
DVS_API int dvs_solver_mark_first(dvs_ctx_t *ctx, uint32_t var);

#define DVS_MARK_NONE  0   /**< decided as any other variable */
#define DVS_MARK_ZERO  1   /**< tried 0 first, in the usual order */
#define DVS_MARK_FIRST 2   /**< decided before every unmarked one, 0 first */

/**
 * Set how the 0/1 variable `var`, which is no group's presence, is
 * decided: DVS_MARK_NONE, DVS_MARK_ZERO or DVS_MARK_FIRST (which is
 * dvs_solver_mark_first()). For grow literals that change role between
 * solves (dv_solve.arrange, level growth): a literal later defined by
 * other constraints is NONE again, and one that only relaxes a demand at
 * the deepest level is ZERO, so a path that ends in it is no conflict but
 * the search still prefers 0.
 *
 * @return  0, DVS_COMPILE_BAD_VAR if `var` is not a 0/1 variable of the
 *          context or `mark` is none of the three, or DVS_COMPILE_NOMEM.
 */
DVS_API int dvs_solver_set_mark(dvs_ctx_t *ctx, uint32_t var, int mark);

/**
 * Keep problem `p` as a TEMPLATE (docs/design/scenario-shapes-design.md
 * 4.2): a set of constraints over its own variables 0..n-1, which
 * dvs_solver_instantiate() copies onto fresh variables. `p` is copied and
 * may be freed. Templates outlive checkpoints.
 *
 * @return  The template's id (0, 1, ...), DVS_COMPILE_ADD_UNSUPPORTED if `p`
 *          has soft constraints, distributions, all-different constraints,
 *          arrays, imports, exports or solve-before edges, DVS_COMPILE_BAD_VAR
 *          if its variables are not 0..n-1, or DVS_COMPILE_NOMEM.
 */
DVS_API int dvs_solver_add_template(dvs_ctx_t *ctx, const dvs_problem_t *p);

/** The number of variables of template `tid`, or 0 if there is none. */
DVS_API uint32_t dvs_template_n_vars(const dvs_ctx_t *ctx, uint32_t tid);

/**
 * Add an INSTANCE of template `tid`: a new 0/1 presence variable, then one
 * new variable per template variable, constrained as the template says
 * while the presence is 1 (dvs_solver_add_constraint_guarded(): the new
 * variables are a group whose presence it is). `*presence` receives its id
 * and `*base` the id of the instance's variable 0, which is `*presence + 1`.
 * A restore of a checkpoint taken before the call removes the instance.
 *
 * @return  as dvs_solver_add_constraint_guarded(); DVS_COMPILE_BAD_VAR for
 *          an unknown template.
 */
DVS_API int dvs_solver_instantiate(dvs_ctx_t *ctx, uint32_t tid, uint32_t *presence,
                                   uint32_t *base);

/**
 * Reachability over an explicit transition graph (docs/design/
 * growing-problems-design.md 4.2). A chain of `n_layers` layers of
 * `n_fields` variables each (`layer_vars`, layer-major) and a label variable
 * per step (`label_vars`, n_layers - 1 of them). The graph is `n_states`
 * states, each `n_fields` values (`states`, state-major), and `n_edges`
 * edges (`edge_from[e]`, `edge_label[e]`, `edge_to[e]`). It holds when
 * every layer is a state of the graph and every step an edge whose label is
 * the step's label variable. A step that may stay put needs an edge
 * (s, l, s) for that.
 *
 * Variables must exist and be at most 63 bits wide. Added as
 * dvs_solver_add_constraint() adds: a restore of an earlier checkpoint
 * removes it.
 *
 * @return 0; -2 if it conflicts at once; -1 on a bad argument or no memory.
 */
DVS_API int dvs_solver_add_reach(dvs_ctx_t *ctx, uint32_t n_layers, uint32_t n_fields,
                                 const uint32_t *layer_vars, const uint32_t *label_vars,
                                 uint32_t n_states, const int64_t *states,
                                 uint32_t n_edges, const uint32_t *edge_from,
                                 const int64_t *edge_label, const uint32_t *edge_to);

/**
 * Every distinct value of the variables `proj` (1 to 16 of them) over the
 * solutions of the context, as it stands (pins included): up to `max_sols`
 * rows of `n_proj` values in `out`. Each solve is a clause-learning search
 * of `seed` and `max_restarts`; the context is left as it was.
 *
 * @return the number of rows; -1 for a bad argument or no memory; -2 if a
 *         solve gave up; -3 if there are more than `max_sols`.
 */
DVS_API int dvs_solver_enumerate(dvs_ctx_t *ctx, uint32_t n_proj, const uint32_t *proj,
                                 uint32_t max_sols, int64_t *out, uint64_t seed,
                                 uint32_t max_restarts);

/** The number of variables in the context: those its problems declared and
 *  those the compile made for itself. A problem passed to
 *  dvs_solver_add_constraint() numbers its new variables from here. */
DVS_API uint32_t dvs_solver_n_vars(const dvs_ctx_t *ctx);

/**
 * Save the context's state.
 *
 * @return  A checkpoint index for dvs_solver_restore(), or -1 if no more
 *          can be opened: a context from dvs_solver_create() holds at most
 *          32 open checkpoints; one from dvs_solver_new() grows its stack
 *          (to about 65,000), and fails only when out of memory.
 */
DVS_API int dvs_solver_checkpoint(dvs_ctx_t *ctx);

/** Return to the state saved by dvs_solver_checkpoint(), dropping pins and
 *  constraints added since. Checkpoint `cp` and every later one are
 *  discarded; take a new checkpoint to restore to the same state again. */
DVS_API void dvs_solver_restore(dvs_ctx_t *ctx, uint32_t cp);

/**
 * Check the current solution against every constraint of `p`, the problem
 * the context was compiled from.
 *
 * @param err  Where to describe each violation, or NULL.
 * Constraints it cannot evaluate (arrays, sums, $countones, $clog2, inside)
 * are skipped.
 *
 * @return  0 if every checked constraint holds, otherwise the number
 *          violated.
 */
DVS_API int dvs_solver_validate_model(dvs_ctx_t *ctx, dvs_problem_t *p, FILE *err);

/* ------------------------------------------------------------------ */
/* Oracle check                                                        */
/* ------------------------------------------------------------------ */
/*
 * A debug/test mode that checks every answer of a context against a
 * reference SMT solver (z3 by default), run as a child process: a solution
 * (DVS_SOLVE_OK) by asking the reference solver whether the problem holds with
 * every variable fixed to dv-solve's value; an UNSAT (from a solve, or from
 * compile) by letting it solve the problem. The problem is translated to
 * SMT-LIB2 independently of dv-solve's own elaboration (see
 * dvs_problem_write_smt2). Each answer is recorded in a run directory, the
 * same format as dv-solve-smt2's DV_ORACLE check; summarise one or many with
 * `python -m dv_solve.oracle report <dir>`. The oracle never changes what
 * dv-solve answers. POSIX only; not thread-safe. See docs/api_oracle_plan.md.
 */

/** A reference solver process and the run directory it records into. */
typedef struct dvs_oracle_s dvs_oracle_t;

/** Options for dvs_oracle_create(). Zero-initialize, then set what you need. */
typedef struct {
    const char *solver;    /* "z3" (NULL: the default) or "bitwuzla"         */
    const char *bin;       /* the solver's executable; NULL: found on PATH   */
    const char *command;   /* instead of solver/bin: a whole command line of a
                            * solver reading SMT-LIB2 on stdin              */
    const char *out_dir;   /* the run directory; %t expands to the UTC time,
                            * %p to the pid. NULL: "dvs-oracle/%t-%p"       */
    const char *tag;       /* free text recorded in run.json                 */
    double      timeout_s; /* per query; 0: 10 seconds                       */
    int         keep_all;  /* 1: also keep transcript.smt2, every script sent */
} dvs_oracle_opts_t;

/** Per-query results, as dvs_oracle_last_result() returns them. */
#define DVS_ORACLE_RES_NONE       (-1) /* nothing checked yet              */
#define DVS_ORACLE_RES_OK            0 /* the reference solver agrees      */
#define DVS_ORACLE_RES_BAD_MODEL     1 /* dv-solve's values violate the
                                        * constraints                      */
#define DVS_ORACLE_RES_BAD_UNSAT     2 /* dv-solve said UNSAT; it is not   */
#define DVS_ORACLE_RES_UNCHECKED     4 /* the reference solver could not
                                        * decide in time                   */
#define DVS_ORACLE_RES_ERROR         5 /* the reference solver failed, or
                                        * the problem could not be
                                        * translated                       */
#define DVS_ORACLE_RES_SKIPPED       6 /* not a sat/unsat answer (TIMEOUT) */

/** Totals over every query so far. */
typedef struct {
    uint64_t queries;
    uint64_t ok, bad_model, bad_unsat, unchecked, error, skipped;
    double   dvs_ms;       /* time dv-solve spent on the checked calls       */
    double   oracle_ms;    /* time the reference solver spent                */
} dvs_oracle_stats_t;

/**
 * Start a reference solver and claim a run directory.
 *
 * @param opts  Options, or NULL for the defaults.
 * @param err   Where to report setup problems and failed checks; NULL for
 *              stderr.
 * @return  The oracle, or NULL if the solver could not be started or the run
 *          directory created (the reason is reported on `err`).
 */
DVS_API dvs_oracle_t *dvs_oracle_create(const dvs_oracle_opts_t *opts, FILE *err);

/** Finalise run.json, stop the reference solver and free the oracle. Detach
 *  (or destroy) every context using it first. */
DVS_API void dvs_oracle_destroy(dvs_oracle_t *o);

/**
 * Check every answer of `ctx` with `o` from now on; NULL detaches. Attach
 * before dvs_solver_compile(): the oracle takes the problem from it. One
 * oracle may serve many contexts.
 *
 * @param label  Names the context in every record (e.g. the fields being
 *               randomized), or NULL.
 * @return  0, or -1 if `ctx` is NULL or memory ran out.
 */
DVS_API int dvs_solver_set_oracle(dvs_ctx_t *ctx, dvs_oracle_t *o, const char *label);

/** The result of the most recent query (DVS_ORACLE_RES_*). */
DVS_API int dvs_oracle_last_result(const dvs_oracle_t *o);

/** Totals so far. */
DVS_API void dvs_oracle_get_stats(const dvs_oracle_t *o, dvs_oracle_stats_t *st);

/** The run directory. Valid until dvs_oracle_destroy(). */
DVS_API const char *dvs_oracle_run_dir(const dvs_oracle_t *o);

/**
 * Write problem `p` as a stand-alone SMT-LIB2 (QF_BV) script: the variables
 * (as v<id>) with their domains, the hard constraints, and (check-sat). This
 * is the translation the oracle uses.
 *
 * @return  0; -1 if part of the problem could not be translated (the script
 *          says what) or the write failed.
 */
DVS_API int dvs_problem_write_smt2(const dvs_problem_t *p, FILE *out);

/* ------------------------------------------------------------------ */
/* Problem handles: one randomize() call site (docs/verilator_problem_buffer.md) */
/* ------------------------------------------------------------------ */

/** A problem buffer compiled once and solved on every dvs_randomize(). */
typedef struct dvs_handle_s dvs_handle_t;

/** dvs_ref_t.layout values. */
enum {
    DVS_REF_SCALAR = 0,  /* one little-endian word of 1, 2, 4 or 8 bytes (the
                          * smallest that holds `width`; Verilator C/S/I/Q);
                          * `width` 1 to 64 */
    DVS_REF_WORDS  = 1   /* ceil(width / 32) uint32_t words, least significant
                          * first: word 0 holds bits 31:0 (Verilator's VlWide /
                          * EData W); `width` 1 to DVS_MAX_WIDTH. Bits of the
                          * top word above `width` are ignored on a read and
                          * written 0 */
};

/** This library reads and writes DVS_REF_WORDS refs, and solves problems
 *  with variables over 64 bits through a handle (dvs_randomize). */
#define DVS_HAS_REF_WORDS 1

/** This library takes distributions whose guard and entries read RAND
 *  variables, solved before the distribution's variable
 *  (dvs_builder_add_dist_ex). */
#define DVS_HAS_DIST_RAND_READS 1

/** This library solves any number of soft constraints in one problem (it
 *  had at most 64: the active set was a 64-bit mask). */
#define DVS_HAS_MANY_SOFTS 1

/** This library takes `solve before` as edges of the problem
 *  (dvs_builder_add_before), per element in a foreach, with the stages
 *  computed when the problem is expanded for the call's sizes; stages are
 *  16 bits (image format 7); and DVS_RANDOMIZE_ORDER_CYCLE. */
#define DVS_HAS_SOLVE_BEFORE 1

/** Where the value of one variable lives. refs[i] is variable i.
 *
 *  A variable over 64 bits takes a DVS_REF_WORDS ref of its width; any
 *  variable may have one. A value is read at the ref's width (extended to
 *  the variable's, by its sign when `is_signed`), and written masked to the
 *  ref's width (a ref wider than the variable gets its sign when the
 *  variable is signed). */
typedef struct {
    void     *addr;       /* the variable's storage, or NULL: not read or written */
    uint32_t  width;      /* bits: 1 to 64 (SCALAR), 1 to DVS_MAX_WIDTH (WORDS) */
    uint8_t   is_signed;  /* a STATE value is sign-extended when set */
    uint8_t   layout;     /* DVS_REF_SCALAR or DVS_REF_WORDS */
    uint16_t  _pad;
} dvs_ref_t;

/**
 * Make a handle for the problem image `buf` of `size` bytes (as
 * dvs_builder_finalize() returns it). The image is copied: `buf` may be freed
 * or be read-only, and need not be aligned. It is compiled on the first
 * dvs_randomize().
 *
 * @return  The handle, or NULL if the image is not a well-formed problem of
 *          DVS_PROBLEM_FORMAT_VERSION (checked before anything in it is
 *          used: the header, then every offset is in range and aligned), or
 *          memory runs out.
 */
DVS_API dvs_handle_t *dvs_handle_new(const void *buf, size_t size);

/** Release a handle and its compiled context. NULL is ignored. */
DVS_API void dvs_handle_free(dvs_handle_t *h);

/** The number of entries dvs_randomize() reads from `refs`: one past the
 *  highest variable id the problem declares. A problem with arrays is solved
 *  by dvs_randomize_arrays() alone. */
DVS_API uint32_t dvs_handle_n_vars(const dvs_handle_t *h);

/** dv_solve.h has dvs_handle_var(). */
#define DVS_HAS_HANDLE_VAR 1

/**
 * Variable `var_id` of the problem of `h`, as it was declared: its width,
 * signedness and kind (dvs_var_kind_t, dvs_writer.h). A program that has the
 * problem only as text (dvs_problem_parse_text) learns from it how to lay
 * out the refs. Any output may be NULL.
 *
 * @return  0; -1 if `h` is NULL or the problem declares no variable
 *          `var_id` (the outputs are then not written).
 */
DVS_API int dvs_handle_var(const dvs_handle_t *h, uint32_t var_id, uint32_t *width,
                           uint8_t *is_signed, uint8_t *kind);

/**
 * Choose the engine before the first dvs_randomize(): the handle's context
 * gets it (dvs_solver_set_engine, which describes AUTO, the default). A
 * problem with STATE or RANDC variables, soft constraints, dist or
 * solve-order stays on CDCL: the bit-blast engine has no pins or value
 * exclusion yet, and its resample ignores the others.
 *
 * @return  0; -1 if `h` is NULL, has already solved, `engine` is unknown, or
 *          BITBLAST is asked of a problem that stays on CDCL.
 */
DVS_API int dvs_handle_set_engine(dvs_handle_t *h, int engine);

/** The engine the handle solves on: CDCL or BITBLAST once it has solved,
 *  else what dvs_handle_set_engine() set. */
DVS_API int dvs_handle_engine(const dvs_handle_t *h);

/** dvs_randomize() return codes. */
enum {
    DVS_RANDOMIZE_OK    = 0,   /* RAND and RANDC values were written      */
    DVS_RANDOMIZE_UNSAT = 1,   /* no solution with these STATE values     */
    DVS_RANDOMIZE_ERROR = -1,  /* unsupported ref or modes, or a compile
                                * error                                  */
    DVS_RANDOMIZE_TOO_LARGE = -2, /* arrays too large: a random size over
                                   * 65535 (dvs_randomize_sizes), or, to
                                   * solve together, over 65536 elements
                                   * (dvs_randomize_arrays); or over
                                   * 4096 objects or 65536 slot-array
                                   * elements (dvs_randomize_parts); or
                                   * over 65535 solve-order stages; or a
                                   * search whose trail of bound changes
                                   * passed its memory cap (1 GiB: e.g.
                                   * a[i] > a[i-1] over ~8190 elements) */
    DVS_RANDOMIZE_NULL = -3,      /* a constraint reads a variable through
                                   * a null handle, and no guard of STATE
                                   * values rules the read out
                                   * (dvs_randomize_parts)              */
    DVS_RANDOMIZE_ORDER_CYCLE = -4, /* the solve-before edges
                                   * (dvs_builder_add_before) order the
                                   * variables of this call's sizes in a
                                   * cycle                               */
    DVS_RANDOMIZE_GAVE_UP = -5    /* the search ran out of its budget: no
                                   * solution found, none shown not to
                                   * exist                              */
};

/**
 * Solve the handle's problem once (SV randomize()). Each STATE variable with
 * a non-NULL ref is pinned to the value read through it; then the values of
 * the RAND and RANDC variables with a non-NULL ref are written through it,
 * masked to the ref's width. On any return but DVS_RANDOMIZE_OK no ref is
 * written. A RANDC variable takes each value it can once per cycle; a cycle
 * ends when no value is left, and an UNSAT call ends every cycle (it is
 * solved once more before it returns DVS_RANDOMIZE_UNSAT). Calls on one
 * handle must not overlap.
 *
 * A problem with a variable over 64 bits is solved on bit-blast (the CDCL
 * engine searches only up to 64), the STATE values pinned by equalities; the
 * instance is kept while they stay the same. Its solve order is not
 * honoured (the solutions are the same). Soft constraints are kept by
 * priority; the values of dist and RANDC variables are drawn, then checked by
 * solving. A RANDC variable over 64 bits is DVS_RANDOMIZE_ERROR
 * (dvs_problem_validate refuses it).
 *
 * An expression over 64 bits whose variables are 64 bits or less, in a
 * problem that stays on CDCL (STATE or RANDC variables, soft constraints, a
 * dist, a solve order, or arrays), is narrowed to an equal one of 64 bits or
 * less where one exists (dvs_narrow.h). What cannot be narrowed is solved
 * the same way on bit-blast.
 *
 * @param refs   dvs_handle_n_vars(h) entries.
 * @param modes  constraint_mode / rand_mode bits. The buffer format has none
 *               yet: pass NULL (non-NULL is DVS_RANDOMIZE_ERROR).
 * @param seed   The sampling seed; the same seed and STATE values give the
 *               same result.
 */
DVS_API int dvs_randomize(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *modes,
                          uint64_t seed);

/** One array of a problem with arrays: `n_elems` elements, packed, each in
 *  the smallest of 1, 2, 4 or 8 bytes that holds the element width (as a
 *  DVS_REF_SCALAR ref), little-endian; an element over 64 bits in
 *  ceil(width / 32) 32-bit words, least significant first (as a
 *  DVS_REF_WORDS ref), so element k is at byte 4 * ceil(width / 32) * k. */
typedef struct {
    void     *data;      /* NULL when n_elems is 0 */
    uint32_t  n_elems;
    uint32_t  _pad;
} dvs_array_ref_t;

/** The number of entries dvs_randomize_arrays() reads from `arrays`: the
 *  arrays the problem declares (dvs_builder_add_array). */
DVS_API uint32_t dvs_handle_n_arrays(const dvs_handle_t *h);

/**
 * Solve the random sizes of a problem with arrays
 * (dvs_builder_set_array_size_random), the first part of a randomize() call
 * whose constraints read sizes: with the constraints that read no element,
 * before any element is solved (IEEE 1800-2023 18.5.8.1). Nothing is written
 * through `refs`. The caller then gives each array its size and calls
 * dvs_randomize_arrays().
 *
 * @param sizes  dvs_handle_n_arrays(h) entries: the current size of each
 *               array on the call; on DVS_RANDOMIZE_OK, each random size is
 *               replaced by the size solved.
 * @return  as dvs_randomize(), or DVS_RANDOMIZE_TOO_LARGE if a size solved is
 *          over 65535 (sizes unchanged). With no random size, DVS_RANDOMIZE_OK.
 */
DVS_API int dvs_randomize_sizes(dvs_handle_t *h, const dvs_ref_t *refs, uint32_t *sizes,
                                uint64_t seed);

/**
 * Solve a problem with arrays once. The size of each array is its
 * `n_elems`, fixed for the call (IEEE 1800-2023 18.5.8.1: sizes are solved
 * before the elements' constraints). The elements of a STATE array are read;
 * those of a RAND array are written, on DVS_RANDOMIZE_OK only. `refs`,
 * `modes` and `seed` are as for dvs_randomize().
 *
 * An array whose elements are constrained only one at a time (in foreachs
 * over it that read nothing random but its element) is solved element by
 * element, for any size. The rest are instantiated for the sizes of the call
 * and compiled; the handle keeps the last few such instantiations.
 *
 * @param arrays  dvs_handle_n_arrays(h) entries.
 * @return  as dvs_randomize(), or DVS_RANDOMIZE_TOO_LARGE.
 */
DVS_API int dvs_randomize_arrays(dvs_handle_t *h, const dvs_ref_t *refs,
                                 const dvs_array_ref_t *arrays, const uint32_t *modes,
                                 uint64_t seed);

/* ------------------------------------------------------------------ */
/* Explaining a failed call: an unsat core                             */
/* ------------------------------------------------------------------ */

/** dv_solve.h has dvs_handle_n_constraints(), dvs_explain_unsat(),
 *  dvs_explain_unsat_parts(), dvs_explain_range() and DVS_RANDOMIZE_GAVE_UP. */
#define DVS_HAS_EXPLAIN 1

/** The number of the caller's constraints: those added with
 *  dvs_builder_add_constraint(), numbered 1, 2, ... in add order, across the
 *  top level and every foreach. 0 for an image built before constraints were
 *  numbered. */
DVS_API uint32_t dvs_handle_n_constraints(const dvs_handle_t *h);

/** dvs_explain_unsat() results. */
enum {
    DVS_EXPLAIN_MINIMAL   = 0,  /* each conflict in `ids` cannot hold, and
                                 * without any one of its constraints the
                                 * rest of it can; without all of them the
                                 * call solves                              */
    DVS_EXPLAIN_PARTIAL   = 1,  /* each conflict in `ids` cannot hold, but
                                 * may not be minimal, or there may be more:
                                 * the budget ran out, or a probe gave up   */
    DVS_EXPLAIN_NOT_UNSAT = 2,  /* the call is not unsatisfiable: it solves,
                                 * or the search gives up                   */
    DVS_EXPLAIN_ERROR     = -1  /* bad arguments, or a part with slots
                                 * (dvs_explain_unsat_parts)              */
};

/**
 * Explain a call that returned DVS_RANDOMIZE_UNSAT: find the conflicts, sets
 * of the caller's constraints that cannot all hold with these STATE values,
 * by solving the problem again without each constraint in turn. Once one is
 * found, its constraints are set aside and the next is looked for among the
 * rest, while those still cannot all hold: the conflicts share no
 * constraint, and each must be resolved for the call to solve. Pass what the
 * failed call was given: `sizes` for dvs_randomize_sizes(), `arrays` for
 * dvs_randomize_arrays(), neither for dvs_randomize(). Nothing is written
 * through `refs`, `sizes` or `arrays`, and the handle is not changed.
 *
 * Soft constraints, distributions, all-differents and solve order are never
 * in a conflict. No conflict with DVS_EXPLAIN_MINIMAL means those, or the
 * STATE values alone, cannot hold. An image built before constraints were
 * numbered has none to remove: its calls are DVS_EXPLAIN_NOT_UNSAT unless
 * that holds.
 *
 * @param budget_ms  stop removing constraints after about this long; 0: no
 *                   limit. Counted in work, not read off a clock, so the same
 *                   call always gives the same answer.
 * @param ids        2 * dvs_handle_n_constraints(h) entries (NULL if none):
 *                   receives the ids of each conflict, ascending, with a 0
 *                   between two conflicts.
 * @param n_ids      receives how many entries.
 * @return  a DVS_EXPLAIN_* value.
 */
DVS_API int dvs_explain_unsat(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *sizes,
                              const dvs_array_ref_t *arrays, uint64_t seed,
                              uint32_t budget_ms, uint32_t *ids, uint32_t *n_ids);

/**
 * Of a call dvs_explain_unsat() explains, given the same arguments: the
 * least and greatest values of RAND variable `var` with which the
 * constraints `ids` names (n_ids of them) can all hold, the caller's other
 * constraints left out. For a conflict less one of its constraints, this is
 * what the rest of it needs of a variable that one reads. Found by halving,
 * with `var` bounded in each solve. If the budget runs out, or a solve gives
 * up, the range is wider than that, but takes in every value that holds.
 * Nothing of the caller's is written.
 *
 * @param budget_ms  stop halving after about this long, counted in work; 0: no
 *                   limit.
 * @param lo, hi     receive the range on DVS_RANDOMIZE_OK.
 * @return  DVS_RANDOMIZE_OK; DVS_RANDOMIZE_UNSAT if the constraints cannot
 *          all hold; DVS_RANDOMIZE_ERROR for bad arguments, an id out of
 *          range, or a `var` that is not a RAND variable of up to 64 bits
 *          (63 unsigned); else what the first solve returned.
 */
DVS_API int dvs_explain_range(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *sizes,
                              const dvs_array_ref_t *arrays, uint64_t seed, uint32_t budget_ms,
                              const uint32_t *ids, uint32_t n_ids, uint32_t var, int64_t *lo,
                              int64_t *hi);

/* ------------------------------------------------------------------ */
/* Randomizing several objects together (IEEE 1800-2023 18.5.8)       */
/* ------------------------------------------------------------------ */

/** The number of slots of a part's problem (dvs_builder_set_n_slots). */
DVS_API uint32_t dvs_handle_n_slots(const dvs_handle_t *h);

/** dvs_slot_t.state values. */
enum {
    DVS_SLOT_NULL     = 0,  /* the handle is null                          */
    DVS_SLOT_INACTIVE = 1,  /* rand_mode(0): the object is not randomized;
                             * the exports imported through it are read   */
    DVS_SLOT_ACTIVE   = 2   /* the object is randomized with this one      */
};

typedef struct dvs_part_s dvs_part_t;

/** One slot of an object: its handle's state, and the object's part. The
 *  slot of a slot array (dvs_builder_add_slot_array) instead gives the
 *  handles the array holds: `n_elems` slots at `elems`. */
typedef struct dvs_slot_s {
    uint32_t    state;      /* DVS_SLOT_*; not read for a slot array */
    uint32_t    n_elems;    /* a slot array: its handles */
    dvs_part_t *child;      /* the object; ignored when state is DVS_SLOT_NULL */
    const struct dvs_slot_s *elems;  /* a slot array: n_elems slots */
} dvs_slot_t;

/** The slot of array `array_id` if it is a slot array, else DVS_NO_SLOT. */
DVS_API uint32_t dvs_handle_array_slot(const dvs_handle_t *h, uint32_t array_id);

/** dvs_handle_array_import() of an array that is not an import. */
#define DVS_NO_IMPORT 0xFFFFFFFFu

/** The array export index that array `array_id` imports
 *  (dvs_builder_add_array_import), or DVS_NO_IMPORT. The dvs_part_t.arrays
 *  entry of an import is not read or written (pass {NULL, 0}). */
DVS_API uint32_t dvs_handle_array_import(const dvs_handle_t *h, uint32_t array_id);

/** One object of a dvs_randomize_parts() call. The part's address is the
 *  object's identity: an object reached through several slots is given by
 *  the same dvs_part_t, and is solved once. The array ref of a slot array
 *  gives its size, its `data` is not read. */
struct dvs_part_s {
    dvs_handle_t     *handle;  /* the problem of the object's class        */
    const dvs_ref_t  *refs;    /* dvs_handle_n_vars(handle) entries; those of
                                * imports are not read                      */
    dvs_array_ref_t  *arrays;  /* dvs_handle_n_arrays(handle) entries       */
    const dvs_slot_t *slots;   /* dvs_handle_n_slots(handle) entries        */
};

/**
 * Solve the object `root` and the objects reached from it through active
 * slots together (SV randomize() on `root`): the constraints of every such
 * object, its imports bound to the exports they name.
 *
 *  - An import through an inactive slot is a STATE value: the export's
 *    current value.
 *  - An import through a null slot is a STATE value of 0. A constraint that
 *    reads it must be guarded by STATE values that rule the read out
 *    (`if (h != null) ... h.x ...`, the guard a STATE bit combined with !,
 *    &&, || and conditions); else the call fails with DVS_RANDOMIZE_NULL.
 *  - A slot array of `n` elements (its array ref's `n_elems`, the size of
 *    the call) holds the handles of its slot's `elems`, then null handles
 *    if it has fewer (a dynamic array resized larger). A foreach over it is
 *    instantiated per element, each with the imports of that element.
 *  - Soft constraints (IEEE 1800-2023 18.5.13): those of an object rank
 *    above those of the objects it reaches, those reached through a later
 *    slot (or a later element of a slot array) above those reached through
 *    an earlier one, and an object reached twice takes the higher rank;
 *    within an object, its own priorities.
 *
 * The problem assembled for a shape (the classes, the state of each slot,
 * the size of each slot array) is kept on `root`'s handle, which keeps the
 * last few shapes. A root
 * with no slots is solved as dvs_randomize_arrays() solves it. Arrays are
 * solved as by dvs_randomize_arrays(), each at its `n_elems`.
 *
 * @return  as dvs_randomize_arrays(); DVS_RANDOMIZE_NULL; or
 *          DVS_RANDOMIZE_TOO_LARGE past 4096 objects or 65536 slot-array
 *          elements.
 */
DVS_API int dvs_randomize_parts(dvs_part_t *root, uint64_t seed);

/**
 * The random sizes of a dvs_randomize_parts() call, solved first, as
 * dvs_randomize_sizes() solves them: on DVS_RANDOMIZE_OK the `n_elems` of
 * each array of a random size is replaced by the size solved; no data is
 * read or written. The caller then gives each array its size and calls
 * dvs_randomize_parts(). A foreach over a slot array is not instantiated
 * here: it has no constraint on a size.
 */
DVS_API int dvs_randomize_parts_sizes(dvs_part_t *root, uint64_t seed);

/** A constraint of a part: its object, and its id there
 *  (dvs_handle_n_constraints). */
typedef struct {
    const dvs_part_t *part;
    uint32_t          id;
} dvs_part_id_t;

/**
 * Explain a dvs_randomize_parts() call (`sizes` 0), or a
 * dvs_randomize_parts_sizes() call (`sizes` 1), that returned
 * DVS_RANDOMIZE_UNSAT, as dvs_explain_unsat() explains a call of one object:
 * the conflicts among the constraints of the objects solved together, each
 * constraint as its part and its id there, with {NULL, 0} between two
 * conflicts. Pass what the failed call was given; nothing is written
 * through it.
 *
 * @param cap    entries of `ids`: at least twice the constraints of every
 *               part reached; fewer is DVS_EXPLAIN_ERROR.
 * @param n_ids  receives how many were stored: in each conflict, by part in
 *               the order the objects are reached, and by id within a part.
 * @return  a DVS_EXPLAIN_* value; DVS_EXPLAIN_NOT_UNSAT also when the call
 *          fails with DVS_RANDOMIZE_NULL.
 */
DVS_API int dvs_explain_unsat_parts(dvs_part_t *root, int sizes, uint64_t seed,
                                    uint32_t budget_ms, dvs_part_id_t *ids, uint32_t cap,
                                    uint32_t *n_ids);

/**
 * How this copy of the library was built, as one line of key=value pairs:
 * commit, dirty (tracked files modified at build time), build_type,
 * optimized (compiled with optimisation), asan, ndebug, cc. Benchmark records
 * carry it, so a result can be traced to the build that produced it.
 */
DVS_API const char *dvs_build_info(void);

/**
 * The file this library's code was loaded from: the shared library actually
 * resolved at run time (LD_LIBRARY_PATH takes precedence over a binary's
 * RUNPATH), or the executable when linked statically. "unknown" where the
 * platform cannot tell.
 */
DVS_API const char *dvs_build_library_path(void);

#ifdef __cplusplus
}
#endif

#endif /* DV_SOLVE_H */
