/**
 * dvs_handle.c — problem handles and dvs_randomize() (V2 of
 * docs/verilator_problem_buffer.md).
 *
 * A handle owns a copy of one problem image and the CDCL context compiled
 * from it on the first call. Every call resets the context, pins the STATE
 * variables to the values read through their refs,
 * runs the seeded fair_pick solve the SMT-LIB front end runs (and
 * bench_vlt_replay's api-cache pass replays), checks the model, and writes
 * RAND and RANDC values back, and then drops its learnt clauses or keeps
 * the ones it used (handle_settle).
 *
 * Engine: the context chooses it (dvs_solver_set_engine, dvs_engine.c); the
 * handle only passes on what dvs_handle_set_engine() asked for. The
 * bit-blast engine has no pins or value exclusion, and its resample ignores
 * soft constraints, dist weights and solve-order, so a problem with any of
 * them stays on CDCL (cdcl_only). What CDCL cannot take, a variable over 64
 * bits or an expression that cannot be narrowed, wide_solve() bit-blasts:
 * STATE values pinned, soft constraints kept by priority, dist and randc
 * values drawn and checked by solving.
 *
 * randc: each RANDC value returned is excluded (dvs_solver_exclude_value,
 * which lasts across resets) and kept in the var's history. The cycle ends
 * when the exclusion would empty the declared range, or when a solve is
 * UNSAT while some history is held; the context has no way to drop an
 * exclusion, so it is then compiled again and the histories that go on are
 * excluded anew. On an UNSAT the call clears every history and solves once
 * more: only then is it UNSAT (a STATE contradiction thus also restarts the
 * cycles).
 */
#include <stdlib.h>
#include <string.h>
#include "dv_solve.h"
#include "dvs_capture.h"
#include "dvs_problem.h"
#include "dvs_presolve.h"
#include "dvs_ctx.h"
#include "dvs_lcg.h"
#include "dvs_search.h"
#include "dvs_tmpl.h"
#include "dvs_bbsolver.h"
#include "dvs_narrow.h"
#include "dvs_bv.h"
#include "dvs_sv.h"
#include "dvs_thread.h"

struct dvs_handle_s {
    dvs_problem_t *p;          /* the copied image                          */
    dvs_ctx_t     *ctx;        /* compiled on the first call                */
    int            compile_rc; /* dvs_solver_compile() result               */
    uint32_t       n_vars;     /* one past the highest declared var_id      */
    uint8_t       *kind;       /* dvs_var_kind_t per var_id                 */
    uint8_t       *declared;   /* 1 when the problem declares the var_id    */
    int64_t      **hist;       /* per RANDC var: values of this cycle       */
    uint32_t      *n_hist, *cap_hist;
    int            stale;      /* recompile before the next solve           */
    int            engine;     /* DVS_ENGINE_* asked for (set_engine)       */
    int            called;     /* a call has run: the engine is settled     */
    int            cdcl_only;  /* STATE or RANDC variables, soft constraints,
                                * dist or solve-order: bitblast cannot solve
                                * the problem as asked                      */
    dvs_tmpl_t    *tmpl;       /* a problem with arrays: it solves the call */
    uint32_t      *exports;    /* var_id per export index                   */
    uint32_t      *aexports;   /* array_id per array export index           */
    int            aimports;   /* an import array: dvs_randomize_parts() alone */
    dvs_shapes_t  *shapes;     /* a part's assembled problems (dvs_parts.c) */
    int            canonical;  /* DVS_CANONICAL=1: dvs_solve_opts_t.canonical */
    int            validate;   /* DVS_VALIDATE=1: re-check each model      */
    /* The clause policy (handle_settle). With the randc histories and the
     * kept clauses it is all a call carries to the next, so a fresh handle
     * that imports them (dvs_handle_import_state) goes on as this one. */
    uint8_t        keep;       /* calls start with the clauses the last one
                                * used; 0: with none                       */
    uint8_t        earned;     /* a period of keeping has paid since the
                                * last drop                                 */
    uint8_t        fired;      /* a kept clause fired in this period        */
    uint32_t       calls;      /* calls so far in this period               */
    uint64_t       sum;        /* their conflicts                           */
    uint64_t       ref;        /* the conflicts of the last dropping period */
    uint32_t       wait;       /* dropping periods before the next trial    */
    uint32_t       backoff;    /* the wait after the next failed trial      */
    uint32_t       n_kept;     /* clauses this call started with            */
    /* The STATE values the last call pinned, (var_id, value) pairs in var_id
     * order: what it learnt holds under them, and is kept for a call that
     * pins the same (handle_open). pins_bad: not recorded (no memory). */
    int64_t       *pins;
    uint32_t       n_pins;
    uint8_t        pins_bad;
    uint32_t       cap_id;     /* DVS_CAPTURE: the id its calls are recorded
                                * with; 0 when not recorded                 */
    uint32_t      *width;      /* declared width per var_id                 */
    int64_t       *lo, *hi;    /* declared bounds per var_id                */
    uint8_t       *sgn;        /* 1: declared signed                        */
    /* Wide problems (a variable over 64 bits, or a constraint the CDCL
     * compile left out; wide_solve). The CDCL engine does not search such
     * variables, so the handle solves them on bit-blast, the STATE values
     * pinned by equalities added to a copy of the problem (wp). The
     * instance is kept while the STATE values stay the same, and then
     * resampled. */
    int             wide;      /* solved by wide_solve: a declared variable
                                * is over 64 bits, or (wide_open) CDCL left
                                * a constraint out of a problem bit-blast
                                * can solve with the STATE values pinned   */
    int             wide_draw; /* the problem has randc or dist variables:
                                * wide_draw() picks their values, anew on
                                * each call                                 */
    uint8_t        *wkeep;     /* n_softs flags, in softs_head order: the
                                * soft constraints a call keeps             */
    int             wkeep_ok;  /* wkeep is the answer for the pins in wkey  */
    uint32_t       *woff;      /* [n_vars + 1]: each var's first limb       */
    uint64_t       *wkey;      /* the pins `wbb` was built for: per var, a
                                * pinned flag limb, then its limbs          */
    uint64_t       *wcur;      /* this call's pins, as wkey                 */
    dvs_problem_t  *wp;        /* the pinned copy wbb blasts                */
    dvs_bbsolver_t *wbb;
    int             wrc;       /* its check's DVS_BB_* verdict              */
    uint32_t       n_user;     /* the caller's constraints, ids 1..n_user;
                                * presolve's are numbered after them        */
};

/* 64-bit limbs of a `width`-bit value. */
static uint32_t n_limbs(uint32_t width) { return (width + 63u) / 64u; }

/* The tables of wide_solve: each var's pins (woff, wkey, wcur). */
static int wide_setup(dvs_handle_t *h) {
    free(h->woff);
    free(h->wkey);
    free(h->wcur);
    h->wkey = h->wcur = NULL;
    h->woff = malloc((h->n_vars + 1) * sizeof *h->woff);
    if (!h->woff) return -1;
    uint64_t nl = 0;
    for (uint32_t v = 0; v < h->n_vars; v++) {
        h->woff[v] = (uint32_t)nl;
        nl += h->declared[v] ? 1 + n_limbs(h->width[v]) : 0;
    }
    h->woff[h->n_vars] = (uint32_t)nl;
    h->wkey = calloc(nl ? nl : 1, sizeof *h->wkey);
    h->wcur = calloc(nl ? nl : 1, sizeof *h->wcur);
    free(h->wkeep);
    h->wkeep = malloc(h->p->n_softs + 1);
    h->wkeep_ok = 0;
    return nl > UINT32_MAX || !h->wkey || !h->wcur || !h->wkeep ? -1 : 0;
}

/* Whether the problem stays on CDCL whatever it reads: STATE or RANDC
 * variables, solve order, soft constraints or dists (cdcl_only), or arrays,
 * whose expansions have STATE variables of their own (a local array's size,
 * an element-local problem's index). Its expressions over 64 bits are
 * narrowed (dvs_narrow.c), the CDCL engine compiling nothing wider. */
static int stays_on_cdcl(const dvs_problem_t *p) {
    if (p->n_arrays || p->n_foreachs || p->n_softs || p->n_dists) return 1;
    for (dvs_expr_t r = p->vars_head; r != EXPR_NULL;) {
        const VarSpec *vs = POOL_PTR(p, r);
        if (vs->kind == DVS_VAR_STATE || vs->kind == DVS_VAR_RANDC || vs->order) return 1;
        r = vs->next;
    }
    return 0;
}

/* `top`: not made inside another API call (dvs_capture_enter). */
static dvs_handle_t *handle_new(const void *buf, size_t size, int top) {
    if (!buf) return NULL;
    dvs_handle_t *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->backoff = 1;
    /* `buf` need not be aligned (an embedded byte array): check the copy. */
    h->p = malloc(size ? size : 1);
    if (!h->p) { free(h); return NULL; }
    memcpy(h->p, buf, size);
    if (dvs_problem_check_image(h->p, size, NULL, 0) != 0) {
        dvs_handle_free(h);
        return NULL;
    }
    /* Without arrays, the solve-before edges are between variables: their
     * stages now (with arrays, each expansion computes its own). A cycle
     * is refused. */
    if (!h->p->n_arrays && !h->p->n_foreachs && h->p->n_befores
            && dvs_problem_apply_befores(h->p) != DVS_RANDOMIZE_OK) {
        dvs_handle_free(h);
        return NULL;
    }
    h->n_user = h->p->next_constraint_id;
    size_t psize = size;
    /* What it cannot narrow stays as it is: solve_once hands the problem to
     * wide_solve. */
    if (stays_on_cdcl(h->p) && !dvs_narrow_has_wide_decl(h->p)
            && dvs_narrow_problem(&h->p, &psize, NULL, 0) < 0) {
        dvs_handle_free(h);
        return NULL;
    }
    dvs_presolve_linear(&h->p, &psize);
    for (dvs_expr_t r = h->p->vars_head; r != EXPR_NULL;) {
        VarSpec *vs = POOL_PTR(h->p, r);
        if (vs->var_id >= h->n_vars) h->n_vars = vs->var_id + 1;
        r = vs->next;
    }
    h->kind = calloc(h->n_vars ? h->n_vars : 1, 1);
    h->declared = calloc(h->n_vars ? h->n_vars : 1, 1);
    h->hist = calloc(h->n_vars ? h->n_vars : 1, sizeof *h->hist);
    h->n_hist = calloc(h->n_vars ? h->n_vars : 1, sizeof *h->n_hist);
    h->cap_hist = calloc(h->n_vars ? h->n_vars : 1, sizeof *h->cap_hist);
    if (!h->kind || !h->declared || !h->hist || !h->n_hist || !h->cap_hist) {
        dvs_handle_free(h);
        return NULL;
    }
    h->width = calloc(h->n_vars ? h->n_vars : 1, sizeof *h->width);
    h->sgn = calloc(h->n_vars ? h->n_vars : 1, 1);
    h->lo = calloc(h->n_vars ? h->n_vars : 1, sizeof *h->lo);
    h->hi = calloc(h->n_vars ? h->n_vars : 1, sizeof *h->hi);
    if (!h->width || !h->sgn || !h->lo || !h->hi) {
        dvs_handle_free(h);
        return NULL;
    }
    h->wide_draw = h->p->n_dists != 0;
    for (dvs_expr_t r = h->p->vars_head; r != EXPR_NULL;) {
        VarSpec *vs = POOL_PTR(h->p, r);
        h->kind[vs->var_id] = vs->kind;
        h->declared[vs->var_id] = 1;
        h->width[vs->var_id] = vs->width;
        h->sgn[vs->var_id] = vs->is_signed ? 1 : 0;
        h->lo[vs->var_id] = vs->lo;
        h->hi[vs->var_id] = vs->hi;
        h->wide |= vs->width > 64;
        h->wide_draw |= vs->kind == DVS_VAR_RANDC;
        h->cdcl_only |= vs->kind == DVS_VAR_STATE || vs->kind == DVS_VAR_RANDC
                        || vs->order != 0;
        r = vs->next;
    }
    h->cdcl_only |= h->p->n_softs != 0 || h->p->n_dists != 0;
    /* Solve order changes only which solution is drawn, never the set, so
     * the wide path solves an ordered problem (without the order). */
    if (h->wide && wide_setup(h)) {
        dvs_handle_free(h);
        return NULL;
    }
    const char *canon = getenv("DVS_CANONICAL");
    h->canonical = canon && *canon == '1';
    const char *val = getenv("DVS_VALIDATE");
    h->validate = val && *val == '1';
    /* An export is a declared variable of this part, not an import. */
    h->exports = malloc((h->p->n_exports ? h->p->n_exports : 1) * sizeof *h->exports);
    if (!h->exports) {
        dvs_handle_free(h);
        return NULL;
    }
    uint32_t k = h->p->n_exports;
    for (dvs_expr_t r = k ? h->p->exports_head : EXPR_NULL; r != EXPR_NULL;) {
        const ExportSpec *e = POOL_PTR(h->p, r);
        if (e->var_id >= h->n_vars || !h->declared[e->var_id]
                || h->kind[e->var_id] == DVS_VAR_IMPORT) {
            dvs_handle_free(h);
            return NULL;
        }
        h->exports[--k] = e->var_id;
        r = e->next;
    }
    /* An array export is a RAND array of this part, not a slot array or an
     * import. */
    h->aexports = malloc((h->p->n_array_exports ? h->p->n_array_exports : 1)
                         * sizeof *h->aexports);
    if (!h->aexports) {
        dvs_handle_free(h);
        return NULL;
    }
    k = h->p->n_array_exports;
    for (dvs_expr_t r = k ? h->p->array_exports_head : EXPR_NULL; r != EXPR_NULL;) {
        const ArrayExportSpec *e = POOL_PTR(h->p, r);
        const ArraySpec *as = NULL;
        for (dvs_expr_t q = h->p->n_arrays ? h->p->arrays_head : EXPR_NULL;
             q != EXPR_NULL && !as;) {
            const ArraySpec *c = POOL_PTR(h->p, q);
            if (c->array_id == e->array_id) as = c;
            q = c->next;
        }
        if (!as || as->slot != DVS_NO_SLOT || as->import_spec != EXPR_NULL
                || as->kind != DVS_VAR_RAND) {
            dvs_handle_free(h);
            return NULL;
        }
        h->aexports[--k] = e->array_id;
        r = e->next;
    }
    for (dvs_expr_t q = h->p->n_arrays ? h->p->arrays_head : EXPR_NULL; q != EXPR_NULL;) {
        const ArraySpec *c = POOL_PTR(h->p, q);
        h->aimports |= c->import_spec != EXPR_NULL;
        q = c->next;
    }
    if ((h->p->n_arrays || h->p->n_foreachs) && !(h->tmpl = dvs_tmpl_new(h->p))) {
        dvs_handle_free(h);
        return NULL;
    }
    if (top) h->cap_id = dvs_capture_handle(buf, size, h->canonical);
    /* DV_ENGINE=cdcl|bitblast, as for dv-solve-smt2: force an engine where
     * the problem allows it. */
    const char *eng = getenv("DV_ENGINE");
    if (eng && (!strcmp(eng, "cdcl") || !strcmp(eng, "bitblast")))
        dvs_handle_set_engine(h, eng[0] == 'c' ? DVS_ENGINE_CDCL : DVS_ENGINE_BITBLAST);
    return h;
}

dvs_handle_t *dvs_handle_new(const void *buf, size_t size) {
    int top = dvs_capture_enter();
    dvs_handle_t *h = handle_new(buf, size, top);
    dvs_capture_leave();
    return h;
}

void dvs_handle_free(dvs_handle_t *h) {
    if (!h) return;
    if (h->ctx) dvs_solver_free(h->ctx);
    dvs_tmpl_free(h->tmpl);
    dvs_shapes_free(h->shapes);
    free(h->exports);
    free(h->aexports);
    for (uint32_t v = 0; h->hist && v < h->n_vars; v++) free(h->hist[v]);
    free(h->hist);
    free(h->pins);
    free(h->n_hist);
    free(h->cap_hist);
    free(h->kind);
    free(h->declared);
    free(h->width);
    free(h->sgn);
    free(h->lo);
    free(h->hi);
    if (h->wbb) dvs_bbsolver_free(h->wbb);
    free(h->wp);
    free(h->woff);
    free(h->wkey);
    free(h->wkeep);
    free(h->wcur);
    free(h->p);
    free(h);
}

uint32_t dvs_handle_n_vars(const dvs_handle_t *h) {
    return h ? h->n_vars : 0;
}

int dvs_handle_var(const dvs_handle_t *h, uint32_t var_id, uint32_t *width,
                   uint8_t *is_signed, uint8_t *kind) {
    if (!h || var_id >= h->n_vars || !h->declared[var_id]) return -1;
    if (width) *width = h->width[var_id];
    if (is_signed) *is_signed = h->sgn[var_id];
    if (kind) *kind = h->kind[var_id];
    return 0;
}

int dvs_handle_set_engine(dvs_handle_t *h, int engine) {
    if (!h || h->ctx || h->called) return -1;
    if (engine != DVS_ENGINE_AUTO && engine != DVS_ENGINE_CDCL
            && engine != DVS_ENGINE_BITBLAST)
        return -1;
    if (engine == DVS_ENGINE_BITBLAST && h->cdcl_only) return -1;
    if (h->tmpl) dvs_tmpl_set_engine(h->tmpl, engine);
    h->engine = engine;
    if (h->cap_id) dvs_capture_engine(h->cap_id, engine);
    return 0;
}

int dvs_handle_engine(const dvs_handle_t *h) {
    if (!h) return DVS_ENGINE_AUTO;
    return h->ctx ? dvs_solver_engine(h->ctx) : h->engine;
}

/* Bytes a ref reads and writes, or 0 if it is not a supported ref. */
static size_t ref_bytes(const dvs_ref_t *rf) {
    if (rf->width == 0) return 0;
    if (rf->layout == DVS_REF_WORDS)
        return rf->width > DVS_MAX_WIDTH ? 0 : 4 * (size_t)((rf->width + 31u) / 32u);
    if (rf->layout != DVS_REF_SCALAR || rf->width > 64) return 0;
    return rf->width <= 8 ? 1 : rf->width <= 16 ? 2 : rf->width <= 32 ? 4 : 8;
}

/* Word i of a DVS_REF_WORDS ref (the words need not be aligned). */
static uint32_t ref_word(const dvs_ref_t *rf, size_t i) {
    uint32_t w;
    memcpy(&w, (const uint8_t *)rf->addr + 4 * i, 4);
    return w;
}

static void ref_set_word(const dvs_ref_t *rf, size_t i, uint32_t w) {
    memcpy((uint8_t *)rf->addr + 4 * i, &w, 4);
}

/* The low 64 bits of the value at `rf`, sign-extended from its width when
 * it is signed. `n`: ref_bytes(rf). */
static int64_t ref_read(const dvs_ref_t *rf, size_t n) {
    uint64_t u = 0;
    if (rf->layout == DVS_REF_WORDS) {
        u = ref_word(rf, 0);
        if (n > 4) u |= (uint64_t)ref_word(rf, 1) << 32;
    } else {
        const uint8_t *a = rf->addr;
        for (size_t i = 0; i < n; i++) u |= (uint64_t)a[i] << (8 * i);
    }
    if (rf->width < 64) {
        u &= (1ull << rf->width) - 1;
        if (rf->is_signed && (u >> (rf->width - 1)) & 1) u |= ~0ull << rf->width;
    }
    return (int64_t)u;
}

/* Write `v` through a DVS_REF_SCALAR ref, masked to its width. */
static void ref_write(const dvs_ref_t *rf, size_t n, int64_t v) {
    uint64_t u = (uint64_t)v;
    if (rf->width < 64) u &= (1ull << rf->width) - 1;
    uint8_t *a = rf->addr;
    for (size_t i = 0; i < n; i++) a[i] = (uint8_t)(u >> (8 * i));
}

/* Bit b of little-endian limbs. */
static int limb_bit(const uint64_t *l, uint32_t b) { return (int)((l[b / 64] >> (b % 64)) & 1); }

/* Keep bits [0, from) of `nl` limbs; set those of [from, nl * 64) to `one`. */
static void limbs_fill(uint64_t *l, uint32_t nl, uint32_t from, int one) {
    for (uint32_t i = from / 64; i < nl; i++) {
        uint64_t keep = i == from / 64 && from % 64 ? (1ull << (from % 64)) - 1
                        : i * 64 < from ? ~0ull : 0;
        l[i] = (l[i] & keep) | (one ? ~keep : 0);
    }
}

/* The value at `rf` as the n_limbs(width) limbs of a `width`-bit variable:
 * read at the ref's width, sign-extended (is_signed) or zero-extended to
 * `width`, the bits above it 0. */
static void ref_read_limbs(const dvs_ref_t *rf, uint64_t *l, uint32_t width) {
    const uint32_t nl = n_limbs(width);
    memset(l, 0, nl * sizeof *l);
    const uint32_t rw = rf->width < width ? rf->width : width;
    if (rf->layout == DVS_REF_WORDS) {
        for (uint32_t i = 0; 32 * i < rw; i++)
            l[i / 2] |= (uint64_t)ref_word(rf, i) << (32 * (i % 2));
    } else {
        l[0] = (uint64_t)ref_read(rf, ref_bytes(rf));
    }
    limbs_fill(l, nl, rw, rf->is_signed && rf->width < width && limb_bit(l, rw - 1));
    limbs_fill(l, nl, width, 0);
}

/* Write the `width`-bit value `l` (n_limbs(width) limbs) through `rf`,
 * masked to the ref's width; a wider ref is filled with the sign of a
 * signed value. */
static void ref_write_limbs(const dvs_ref_t *rf, const uint64_t *l, uint32_t width,
                            int is_signed) {
    if (rf->layout != DVS_REF_WORDS) {
        int64_t v = (int64_t)l[0];
        if (width < 64 && is_signed && limb_bit(l, width - 1)) v |= (int64_t)(~0ull << width);
        ref_write(rf, ref_bytes(rf), v);
        return;
    }
    const uint32_t nw = (rf->width + 31u) / 32u;
    const uint32_t fill = is_signed && limb_bit(l, width - 1) ? ~0u : 0u;
    for (uint32_t i = 0; i < nw; i++) {
        uint32_t w;
        if (32 * i >= width) {
            w = fill;
        } else {
            w = (uint32_t)(l[i / 2] >> (32 * (i % 2)));
            if (32 * (i + 1) > width)
                w = (w & ((1u << (width % 32)) - 1)) | (fill & ~((1u << (width % 32)) - 1));
        }
        if (i == nw - 1 && rf->width % 32) w &= (1u << (rf->width % 32)) - 1;
        ref_set_word(rf, i, w);
    }
}

/* Does a call with refs pin the STATE values the last one did? */
static int pins_same(const dvs_handle_t *h, const dvs_ref_t *refs) {
    if (h->pins_bad) return 0;
    uint32_t k = 0;
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_STATE || !refs[v].addr) continue;
        if (k == h->n_pins || h->pins[2 * k] != v
                || h->pins[2 * k + 1] != ref_read(&refs[v], ref_bytes(&refs[v])))
            return 0;
        k++;
    }
    return k == h->n_pins;
}

/* Compile the context (again, when stale) and exclude the held randc values.
 * same_pins: the call pins the STATE values the last one did, so the clauses
 * settled after it, learnt under those pins, still hold. */
static int handle_open(dvs_handle_t *h, int same_pins) {
    if (h->ctx && !h->stale) {
        if (same_pins) {
            dvs_search_reset_same_pins(h->ctx);
        } else {
            /* It drops what was learnt under the context's pins; imported
             * clauses assume the recorded pins without the context's. */
            const int imported = !h->ctx->n_root_pins && h->n_pins;
            dvs_solver_reset(h->ctx);
            if (imported && h->ctx->lcg) lcg_reset((LCGCtx *)h->ctx->lcg);
        }
        return 0;
    }
    if (h->ctx) dvs_solver_free(h->ctx);
    h->stale = 0;
    h->ctx = dvs_solver_new(NULL);
    if (!h->ctx) return -1;
    dvs_solver_set_engine(h->ctx, h->engine);
    h->compile_rc = dvs_solver_compile(h->ctx, h->p);
    if (h->compile_rc != DVS_COMPILE_OK) return 0;
    int held = 0;
    for (uint32_t v = 0; v < h->n_vars; v++)
        for (uint32_t k = 0; k < h->n_hist[v]; k++, held = 1)
            if (dvs_solver_exclude_value(h->ctx, v, h->hist[v][k]) != 0) return -1;
    /* An exclusion at a bound also tightens it, until the next reset: start
     * from the root every later call starts from (the holes alone). */
    if (held) dvs_solver_reset(h->ctx);
    return 0;
}

/* solve_once: CDCL cannot solve the problem whole; wide_solve can (not a
 * DVS_RANDOMIZE_* code). */
#define RANDOMIZE_PINNED 0x7FFF

static int solve_once(dvs_handle_t *h, const dvs_ref_t *refs, uint64_t seed) {
    if (handle_open(h, pins_same(h, refs)) != 0) return DVS_RANDOMIZE_ERROR;
    if (h->compile_rc == DVS_COMPILE_UNSAT) return DVS_RANDOMIZE_UNSAT;
    /* CDCL left a constraint out (one over 64 bits it could not narrow), or
     * refused the problem for a width: solved on bit-blast with the STATE
     * values pinned, as a wide problem is. Not when the caller asked for
     * CDCL. */
    if ((h->compile_rc > 0 || h->compile_rc == DVS_COMPILE_UNSUPPORTED_WIDTH)
            && h->engine != DVS_ENGINE_CDCL)
        return RANDOMIZE_PINNED;
    if (h->compile_rc != DVS_COMPILE_OK) return DVS_RANDOMIZE_ERROR;
    /* A dist with a guard, bound or weight CDCL cannot evaluate (one over 64
     * bits) goes the same way. */
    const int unread_rc = h->engine != DVS_ENGINE_CDCL ? RANDOMIZE_PINNED : DVS_RANDOMIZE_ERROR;

    if (!h->pins && h->n_vars) h->pins = malloc(2 * (size_t)h->n_vars * sizeof *h->pins);
    h->n_pins = 0;
    h->pins_bad = h->n_vars && !h->pins;
    for (uint32_t v = 0; h->pins && v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_STATE || !refs[v].addr) continue;
        h->pins[2 * h->n_pins] = v;
        h->pins[2 * h->n_pins++ + 1] = ref_read(&refs[v], ref_bytes(&refs[v]));
    }
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_STATE || !refs[v].addr) continue;
        if (dvs_solver_pin_var(h->ctx, v, ref_read(&refs[v], ref_bytes(&refs[v]))) != 0)
            return DVS_RANDOMIZE_UNSAT;
    }
    /* The compile's problem keeps the offsets of h->p (dvs_sv.c copies). */
    dvs_solver_eval_dists(h->ctx, h->p);
    if (h->ctx->dist_unread) return unread_rc;

    /* The front end's options (smt2_frontend.c, _cmd_check_sat_body), but
     * the search takes max_conflicts as its restart unit: at 10000 a solve
     * never restarted, and one stuck under a bad early decision ran to the
     * trail cap (simbench sum_partition on CDCL: 434 ms -> 7.3 ms per call
     * at 100). The conflict budget, the product, is kept. */
    dvs_solve_opts_t o;
    memset(&o, 0, sizeof o);
    o.seed = seed;
    o.max_conflicts = 100;
    o.max_restarts = 100000;
    o.use_lcg = 1;
    o.use_phase_save = 1;
    o.fair_pick = 1;
    o.canonical = (uint8_t)h->canonical;
    const uint64_t w0 = dvs_ctx_work_base(h->ctx), c0 = h->ctx->conflict_count;
    dvs_result_t res = dvs_solver_solve(h->ctx, &o);
    dvs_work_charge(dvs_ctx_work_since(h->ctx, w0, c0));
    if (h->ctx->dist_unread) return unread_rc;   /* one read during the search */
    if (res == DVS_SOLVE_UNSAT) return DVS_RANDOMIZE_UNSAT;
    /* The search's trail outgrew its memory cap: too large, not an error. */
    if (res == DVS_SOLVE_TIMEOUT && h->ctx->bail_reason == DVS_BAIL_TRAIL)
        return DVS_RANDOMIZE_TOO_LARGE;
    if (res == DVS_SOLVE_TIMEOUT) return DVS_RANDOMIZE_GAVE_UP;
    if (res != DVS_SOLVE_OK) return DVS_RANDOMIZE_ERROR;
    /* Compile took every constraint (compile_rc), so a model the propagators
     * accept satisfies the problem: re-checking it only finds solver bugs.
     * It cost 7-26% of a riscv-dv run, so tests turn it on (ctest does). */
    if (h->validate && dvs_solver_validate_model(h->ctx, h->p, NULL) != 0)
        return DVS_RANDOMIZE_ERROR;
    return DVS_RANDOMIZE_OK;
}

/* Write RAND/RANDC values through the refs; exclude each RANDC value. An
 * exclusion discards the search, and with it the model, so every value is
 * read (into the history slot) before the first exclusion. */
static void write_back(dvs_handle_t *h, const dvs_ref_t *refs) {
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v]) continue;
        if (h->kind[v] != DVS_VAR_RAND && h->kind[v] != DVS_VAR_RANDC) continue;
        int64_t x = dvs_solver_get_value(h->ctx, v);
        if (refs[v].addr && refs[v].layout == DVS_REF_WORDS) {
            uint64_t l = (uint64_t)x;
            ref_write_limbs(&refs[v], &l, h->width[v], h->sgn[v]);
        } else if (refs[v].addr) {
            ref_write(&refs[v], ref_bytes(&refs[v]), x);
        }
        if (h->kind[v] != DVS_VAR_RANDC) continue;
        if (h->n_hist[v] == h->cap_hist[v]) {
            uint32_t cap = h->cap_hist[v] ? 2 * h->cap_hist[v] : 16;
            int64_t *n = realloc(h->hist[v], cap * sizeof *n);
            if (!n) {
                /* No room: drop the history (pass 2 skips cap 0). */
                free(h->hist[v]);
                h->hist[v] = NULL;
                h->n_hist[v] = h->cap_hist[v] = 0;
                h->stale = 1;
                continue;
            }
            h->hist[v] = n;
            h->cap_hist[v] = cap;
        }
        h->hist[v][h->n_hist[v]] = x;   /* not yet held: n_hist unchanged */
    }
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_RANDC) continue;
        if (h->n_hist[v] == h->cap_hist[v]) continue;   /* realloc failed */
        int64_t x = h->hist[v][h->n_hist[v]];
        if (dvs_solver_exclude_value(h->ctx, v, x) == 0) {
            h->n_hist[v]++;
        } else {
            /* The cycle is complete: start the next one. */
            h->n_hist[v] = 0;
            h->stale = 1;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Wide problems: bit-blast with the STATE values pinned                */
/* ------------------------------------------------------------------ */

static uint64_t mix64(uint64_t z) {
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}

static void wide_drop(dvs_handle_t *h) {
    if (h->wbb) dvs_bbsolver_free(h->wbb);
    h->wbb = NULL;
    free(h->wp);
    h->wp = NULL;
}

/* The model's value of a variable of 64 bits or less. As the context's
 * bit-blast engine does (dvs_engine.c): a variable no constraint reads may
 * come back outside its declared bounds, and is then drawn between them from
 * the seed. */
static int wide_value(const dvs_handle_t *h, uint32_t v, uint64_t seed, uint64_t *l) {
    int64_t x = 0;
    uint64_t span = (uint64_t)h->hi[v] - (uint64_t)h->lo[v] + 1;   /* 0: all 2^64 */
    if (dvs_bbsolver_value(h->wbb, v, &x) != 0
            || (uint64_t)x - (uint64_t)h->lo[v] > span - 1) {
        uint64_t r = mix64(seed * 0x9e3779b97f4a7c15ull + v + 1);
        x = (int64_t)((uint64_t)h->lo[v] + (span ? r % span : r));
    }
    l[0] = (uint64_t)x;
    limbs_fill(l, 1, h->width[v], 0);
    return 0;
}

/* What a call adds to the problem beside the STATE pins: `var` is lo (hi
 * NULL) or lies in lo..hi, n_limbs(width) limbs each. */
typedef struct {
    uint32_t        var;
    const uint64_t *lo, *hi;
} fact_t;

/* A constraint `root` in q; -1 when it does not fit. */
static int wide_assert(dvs_problem_t *q, dvs_expr_t root) {
    return root == EXPR_NULL || problem_add_constraint(q, root) == EXPR_NULL ? -1 : 0;
}

static dvs_expr_t wide_const(const dvs_handle_t *h, dvs_problem_t *q, uint32_t v,
                             const uint64_t *l) {
    return expr_const_wide(q, n_limbs(h->width[v]), l, h->width[v], h->sgn[v]);
}

static int wide_fact(const dvs_handle_t *h, dvs_problem_t *q, uint32_t v,
                     const uint64_t *lo, const uint64_t *hi) {
    dvs_expr_t x = expr_var(q, v), a = wide_const(h, q, v, lo);
    dvs_expr_t b = hi ? wide_const(h, q, v, hi) : a;
    if (x == EXPR_NULL || a == EXPR_NULL || b == EXPR_NULL) return -1;
    return wide_assert(q, hi ? expr_in_range(q, x, a, b) : expr_binary(q, DVS_BIN_EQ, x, a));
}

/* The declared bounds of a variable over 64 bits, as limbs of its width; 0
 * when it is declared with no range (dvs_builder_add_var). */
static int wide_range(const dvs_handle_t *h, uint32_t v, uint64_t *lo, uint64_t *hi) {
    const uint32_t nl = n_limbs(h->width[v]);
    const int s = h->sgn[v], no_lo = h->lo[v] == (s ? INT64_MIN : 0), no_hi = h->hi[v] == INT64_MAX;
    if (h->width[v] <= 64 || (no_lo && no_hi)) return 0;
    for (uint32_t i = 0; i < nl; i++) {
        lo[i] = i ? (s && h->lo[v] < 0 ? ~0ull : 0) : (uint64_t)h->lo[v];
        hi[i] = i ? (s && h->hi[v] < 0 ? ~0ull : 0) : (uint64_t)h->hi[v];
    }
    /* No bound on one side: the extreme of the type. */
    const uint32_t top = h->width[v] - (s ? 1 : 0);
    if (no_lo) { memset(lo, 0, nl * sizeof *lo); limbs_fill(lo, nl, top, s); }
    if (no_hi) { memset(hi, 0xff, nl * sizeof *hi); limbs_fill(hi, nl, top, 0); }
    limbs_fill(lo, nl, h->width[v], 0);
    limbs_fill(hi, nl, h->width[v], 0);
    return 1;
}

/* A copy of the problem to blast, NULL when memory runs out. Added to it: the
 * STATE pins of h->wcur, the facts, the declared range of each variable over
 * 64 bits (bit-blast keeps to it only where a constraint reads the variable),
 * and with `excl` the randc values held.
 * Its dists are dropped (a dist draws, it does not constrain), and its soft
 * constraints too, those `keep` flags becoming hard; keep NULL: they stay.
 * `room`: pool bytes for the caller. */
static dvs_problem_t *wide_build(const dvs_handle_t *h, const uint8_t *keep, int excl,
                                 const fact_t *f, uint32_t nf, uint64_t room) {
    const dvs_problem_t *p = h->p;
    uint64_t extra = room + 64;
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v]) continue;
        if (h->wcur[h->woff[v]]) extra += 256 + 8 * (uint64_t)n_limbs(h->width[v]);
        if (h->width[v] > 64) extra += 384 + 16 * (uint64_t)n_limbs(h->width[v]);
        if (excl) extra += 256 + 64 * (uint64_t)h->n_hist[v];
    }
    for (uint32_t i = 0; i < nf; i++) extra += 384 + 16 * (uint64_t)n_limbs(h->width[f[i].var]);
    if (keep) extra += 64 * (uint64_t)p->n_softs;
    const uint64_t cap = (uint64_t)p->pool.used + extra;
    if (cap > UINT32_MAX - 64) return NULL;
    dvs_problem_t *q = malloc(sizeof *q + (size_t)cap);
    if (!q) return NULL;
    memcpy(q, p, sizeof *q + p->pool.used);
    q->pool.capacity = (uint32_t)cap;
    q->dists_head = EXPR_NULL;
    q->n_dists = 0;
    int bad = 0;
    if (keep) {
        uint32_t i = 0;
        for (dvs_expr_t r = p->n_softs ? p->softs_head : EXPR_NULL; r != EXPR_NULL && !bad; i++) {
            const SoftSpec *ss = POOL_PTR(p, r);
            if (keep[i]) bad = wide_assert(q, ss->root);
            r = ss->next;
        }
        q->softs_head = EXPR_NULL;
        q->n_softs = 0;
    }
    for (uint32_t v = 0; v < h->n_vars && !bad; v++) {
        if (!h->declared[v]) continue;
        const uint64_t *k = &h->wcur[h->woff[v]];
        if (k[0]) bad = wide_fact(h, q, v, k + 1, NULL);
        if (h->width[v] > 64 && !(h->lo[v] == (h->sgn[v] ? INT64_MIN : 0) && h->hi[v] == INT64_MAX)) {
            uint64_t *b = malloc(2 * (size_t)n_limbs(h->width[v]) * sizeof *b);
            bad |= !b || (wide_range(h, v, b, b + n_limbs(h->width[v]))
                          && wide_fact(h, q, v, b, b + n_limbs(h->width[v])));
            free(b);
        }
        if (!excl || !h->n_hist[v] || bad) continue;
        dvs_expr_t *e = malloc(h->n_hist[v] * sizeof *e);
        if (!e) { bad = 1; break; }
        for (uint32_t i = 0; i < h->n_hist[v]; i++) {
            const uint64_t l = (uint64_t)h->hist[v][i];
            e[i] = wide_const(h, q, v, &l);
            bad |= e[i] == EXPR_NULL;
        }
        dvs_expr_t x = expr_var(q, v);
        dvs_expr_t in = bad || x == EXPR_NULL ? EXPR_NULL
                                              : expr_in_set(q, x, h->n_hist[v], e);
        free(e);
        bad = in == EXPR_NULL || wide_assert(q, expr_unary(q, DVS_UN_NOT, in));
    }
    for (uint32_t i = 0; i < nf && !bad; i++) bad = wide_fact(h, q, f[i].var, f[i].lo, f[i].hi);
    if (bad) { free(q); return NULL; }
    return q;
}

/* Solve wide_build's problem. On SAT it becomes the handle's instance, whose
 * model the call reads. `again`: later calls will resample it. */
static int wide_try(dvs_handle_t *h, const uint8_t *keep, int excl, const fact_t *f,
                    uint32_t nf, uint64_t seed, int again) {
    dvs_problem_t *q = wide_build(h, keep, excl, f, nf, 0);
    dvs_bbsolver_t *bb = q ? dvs_bbsolver_new(NULL, q) : NULL;
    if (!bb) { free(q); return DVS_BB_ERROR; }
    if (again) dvs_bbsolver_set_resample(bb, 1);
    int rc = dvs_bbsolver_check(bb, seed);
    if (rc != DVS_BB_SAT) {
        /* UNKNOWN is left to a search that stopped, which gave up */
        if (rc == DVS_BB_UNKNOWN && !dvs_bbsolver_gave_up(bb)) rc = DVS_BB_ERROR;
        dvs_bbsolver_free(bb);
        free(q);
        return rc;
    }
    wide_drop(h);
    h->wp = q;
    h->wbb = bb;
    return rc;
}

/* The soft constraints to keep, by priority, into h->wkeep (the relaxation of
 * dvs_solver_solve); UNSAT when the hard constraints have no solution. */
static int wide_softs(dvs_handle_t *h, int excl, uint64_t seed) {
    dvs_problem_t *q = wide_build(h, NULL, excl, NULL, 0, 0);
    if (!q) return DVS_BB_ERROR;
    dvs_bbsolver_t *bb = NULL;
    int rc = dvs_bbsolver_check_maxsat(NULL, q, seed, &bb, h->wkeep, h->p->n_softs);
    if (bb) dvs_bbsolver_free(bb);
    free(q);
    return rc;
}

/* ---- Drawing randc and dist values --------------------------------- */

/* One dist entry in the variable's domain: lo..hi, n_limbs(width) limbs. */
typedef struct {
    uint64_t *lo, *hi;
    uint64_t  weight;          /* of the whole range */
} draw_ent_t;

typedef struct {
    uint32_t    var;
    uint8_t     randc, late;   /* late: its dist reads RAND values          */
    uint8_t     done;
    draw_ent_t *ent;
    uint32_t    n_ent;
    uint64_t   *val;           /* the value drawn                           */
} draw_t;

typedef struct mblk { struct mblk *next; } mblk_t;   /* 16 bytes, then the data */

typedef struct {
    dvs_handle_t *h;
    uint64_t      seed, rng;
    mblk_t       *mem;
    draw_t       *d;
    uint32_t      n_d;
    fact_t       *f;           /* settled                                   */
    uint32_t      n_f;
    int           excl;        /* the randc histories are constraints       */
} draws_t;

static void *dr_alloc(draws_t *D, size_t n) {
    mblk_t *b = calloc(1, 16 + n);
    if (!b) return NULL;
    b->next = D->mem;
    D->mem = b;
    return (char *)b + 16;
}

static uint64_t dr_rand(draws_t *D) { return mix64(D->rng += 0x9e3779b97f4a7c15ull); }

/* r: uniform in lo..hi (width w, wrapping). */
static void dr_uniform(draws_t *D, uint64_t *r, const uint64_t *lo, const uint64_t *hi,
                       uint32_t w) {
    const uint32_t nl = n_limbs(w);
    uint64_t *span = dr_alloc(D, nl * sizeof *span);
    if (!span) { dvs_bv_copy(r, lo, w); return; }
    dvs_bv_sub(span, hi, lo, w);
    uint32_t bits = w;
    while (bits && !limb_bit(span, bits - 1)) bits--;
    for (int t = 0;; t++) {
        for (uint32_t i = 0; i < nl; i++) r[i] = dr_rand(D);
        limbs_fill(r, nl, t < 64 || !bits ? bits : bits - 1, 0);
        if (dvs_bv_ucmp(r, span, w) <= 0) break;
    }
    dvs_bv_add(r, r, lo, w);
}

/* A value of randc variable v not in its history, uniformly; -1: none. */
static int dr_randc(draws_t *D, uint32_t v, uint64_t *val) {
    const dvs_handle_t *h = D->h;
    const uint64_t lo = (uint64_t)h->lo[v], span = (uint64_t)h->hi[v] - lo;
    const uint32_t nh = h->n_hist[v];
    uint64_t x = 0;
    int found = 0;
    if (nh > span) return -1;
    for (int t = 0; t < 16 && !found; t++) {
        x = span == UINT64_MAX ? dr_rand(D) : dr_rand(D) % (span + 1);
        found = 1;
        for (uint32_t i = 0; i < nh && found; i++) found = (uint64_t)h->hist[v][i] - lo != x;
    }
    if (!found) {
        /* Most are held, so the domain is small: the k-th that is not. */
        uint8_t *held = calloc((size_t)(span / 8 + 1), 1);
        if (!held) return -1;
        for (uint32_t i = 0; i < nh; i++) {
            uint64_t o = (uint64_t)h->hist[v][i] - lo;
            if (o <= span) held[o / 8] |= (uint8_t)(1u << (o % 8));
        }
        uint64_t left = 0;
        for (uint64_t o = 0; o <= span; o++) left += !((held[o / 8] >> (o % 8)) & 1);
        uint64_t k = left ? dr_rand(D) % left : 0;
        for (uint64_t o = 0; o <= span && left && !found; o++)
            if (!((held[o / 8] >> (o % 8)) & 1) && k-- == 0) { x = o; found = 1; }
        free(held);
        if (!found) return -1;
    }
    val[0] = lo + x;
    limbs_fill(val, 1, h->width[v], 0);
    return 0;
}

/* Draw a value for `d`: -1 when it has none to draw. */
static int dr_value(draws_t *D, draw_t *d) {
    if (d->randc) return dr_randc(D, d->var, d->val);
    uint64_t total = 0;
    for (uint32_t i = 0; i < d->n_ent; i++) total += d->ent[i].weight;
    if (!total) return -1;
    uint64_t roll = dr_rand(D) % total;
    uint32_t i = 0;
    while (roll >= d->ent[i].weight) roll -= d->ent[i++].weight;
    dr_uniform(D, d->val, d->ent[i].lo, d->ent[i].hi, D->h->width[d->var]);
    return 0;
}

/* `x` of type (w, s), compared with variable v, as a signed value of cw bits
 * (more than either has): what v must equal to match it. */
static void dr_conv(draws_t *D, uint64_t *r, uint32_t cw, const uint64_t *x, uint32_t w, int s,
                    uint32_t v) {
    const uint32_t vw = D->h->width[v];
    uint64_t *t = w <= vw ? dr_alloc(D, n_limbs(vw) * sizeof *t) : NULL;
    if (t) {
        (s ? dvs_bv_sext : dvs_bv_zext)(t, vw, x, w);
        x = t; w = vw; s = D->h->sgn[v];
    }
    (s ? dvs_bv_sext : dvs_bv_zext)(r, cw, x, w);
}

/* Add the entry lo..hi (types (lw, ls), (hw, hs)) to `d`, clipped to the
 * variable's domain. */
static int dr_entry(draws_t *D, draw_t *d, const uint64_t *lo, uint32_t lw, int ls,
                    const uint64_t *hi, uint32_t hw, int hs, uint32_t weight, int per_value,
                    uint32_t n_all) {
    const dvs_handle_t *h = D->h;
    const uint32_t v = d->var, w = h->width[v];
    if (!weight) return 0;
    uint32_t cw = w > lw ? w : lw;
    if (hw > cw) cw = hw;
    cw += 2;
    const uint32_t nc = n_limbs(cw);
    uint64_t *b = dr_alloc(D, 6 * (size_t)nc * sizeof *b);
    if (!b) return -1;
    uint64_t *l = b, *u = b + nc, *dl = b + 2 * nc, *dh = b + 3 * nc, *n = b + 4 * nc;
    dr_conv(D, l, cw, lo, lw, ls, v);
    dr_conv(D, u, cw, hi, hw, hs, v);
    if (w <= 64) {
        const uint64_t a = (uint64_t)h->lo[v], z = (uint64_t)h->hi[v];
        (h->sgn[v] ? dvs_bv_sext : dvs_bv_zext)(dl, cw, &a, w);
        (h->sgn[v] ? dvs_bv_sext : dvs_bv_zext)(dh, cw, &z, w);
    } else {
        dvs_bv_zero(dl, cw);
        dvs_bv_zero(dh, cw);
        limbs_fill(dh, nc, 0, 1);
        limbs_fill(dh, nc, w - (h->sgn[v] ? 1 : 0), 0);
        if (h->sgn[v]) dvs_bv_not(dl, dh, cw);
        if (wide_range(h, v, n, n + nc)) {
            (h->sgn[v] ? dvs_bv_sext : dvs_bv_zext)(dl, cw, n, w);
            (h->sgn[v] ? dvs_bv_sext : dvs_bv_zext)(dh, cw, n + nc, w);
        }
    }
    if (dvs_bv_scmp(l, dl, cw) < 0) l = dl;
    if (dvs_bv_scmp(u, dh, cw) > 0) u = dh;
    if (dvs_bv_scmp(l, u, cw) > 0) return 0;
    draw_ent_t *e = &d->ent[d->n_ent++];
    e->weight = weight;
    if (per_value) {
        /* weight * (hi - lo + 1), kept small enough that a sum cannot wrap */
        const uint64_t most = (UINT64_MAX >> 1) / n_all;
        dvs_bv_sub(n, u, l, cw);
        int big = n[0] >= most;
        for (uint32_t i = 1; i < nc; i++) big |= n[i] != 0;
        e->weight = big || (n[0] + 1) > most / weight ? most : (n[0] + 1) * weight;
    }
    limbs_fill(l, nc, w, 0);
    limbs_fill(u, nc, w, 0);
    e->lo = l;
    e->hi = u;
    return 0;
}

typedef struct { uint32_t w; uint8_t s; uint64_t *l; } ex_val_t;

/* The values of a dist's guard and entry expressions, the variables they
 * read being pinned by the facts: solved, as `aux == expression`, in a
 * problem with no other constraint. */
static int dr_eval(draws_t *D, const DistSpec *ds, ex_val_t *out) {
    dvs_handle_t *h = D->h;
    const uint32_t n = dist_spec_n_exprs(ds);
    /* The facts, and per expression a variable and an equality. The pins are
     * added a second time below, once the constraints are gone. */
    uint64_t room = 384 * (uint64_t)n + 384 * (uint64_t)h->n_vars
                    + 16 * (uint64_t)h->woff[h->n_vars];
    for (uint32_t i = 0; i < D->n_f; i++)
        room += 384 + 16 * (uint64_t)n_limbs(h->width[D->f[i].var]);
    dvs_problem_t *q = wide_build(h, NULL, 0, NULL, 0, room);
    dvs_bbsolver_t *bb = NULL;
    int rc = -1;
    if (!q) return -1;
    q->constraints_head = q->softs_head = q->allDiff_head = EXPR_NULL;
    q->n_constraints = q->n_softs = q->n_alldiffs = 0;
    for (uint32_t v = 0; v < h->n_vars; v++)
        if (h->declared[v] && h->wcur[h->woff[v]]
                && wide_fact(h, q, v, &h->wcur[h->woff[v] + 1], NULL))
            goto out;
    for (uint32_t i = 0; i < D->n_f; i++)
        if (!D->f[i].hi && wide_fact(h, q, D->f[i].var, D->f[i].lo, NULL)) goto out;
    for (uint32_t i = 0; i < n; i++) {
        dvs_expr_t e = dist_spec_expr(ds, i);
        ex_val_t *o = &out[i];
        if (e == EXPR_NULL) continue;
        if (dvs_sv_expr_type(q, e, &o->w, &o->s)) goto out;
        const int64_t lo = !o->s ? 0 : o->w >= 64 ? INT64_MIN : -(int64_t)(1ull << (o->w - 1));
        const int64_t hi = o->w > 64  ? INT64_MAX
                           : o->s     ? (int64_t)((1ull << (o->w - 1)) - 1)
                           : o->w < 64 ? (int64_t)((1ull << o->w) - 1) : -1;
        if (problem_add_var(q, h->n_vars + i, o->w, o->s, lo, hi) == EXPR_NULL) goto out;
        dvs_expr_t x = expr_var(q, h->n_vars + i);
        if (x == EXPR_NULL || wide_assert(q, expr_binary(q, DVS_BIN_EQ, x, e))) goto out;
    }
    if (!(bb = dvs_bbsolver_new(NULL, q)) || dvs_bbsolver_check(bb, 1) != DVS_BB_SAT) goto out;
    for (uint32_t i = 0; i < n; i++) {
        ex_val_t *o = &out[i];
        if (!o->w) continue;
        if (!(o->l = dr_alloc(D, n_limbs(o->w) * sizeof *o->l))) goto out;
        if (o->w > 64 ? dvs_bbsolver_value_wide(bb, h->n_vars + i, o->l, n_limbs(o->w)) != 0
                      : dvs_bbsolver_value(bb, h->n_vars + i, (int64_t *)o->l) != 0)
            goto out;
        limbs_fill(o->l, n_limbs(o->w), o->w, 0);
    }
    rc = 0;
out:
    if (bb) dvs_bbsolver_free(bb);
    free(q);
    return rc;
}

/* The entries of d's distribution as this call has them: the first added one
 * on the variable whose guard holds and that has a weight. */
static int dr_entries(draws_t *D, draw_t *d) {
    const dvs_problem_t *p = D->h->p;
    d->n_ent = 0;
    uint32_t n = 0, k = 0;
    for (dvs_expr_t r = p->dists_head; r != EXPR_NULL; r = ((const DistSpec *)POOL_PTR(p, r))->next)
        n += ((const DistSpec *)POOL_PTR(p, r))->var_id == d->var;
    const DistSpec **ds = dr_alloc(D, (n + 1) * sizeof *ds);
    if (!ds) return -1;
    for (dvs_expr_t r = p->dists_head; r != EXPR_NULL;) {
        const DistSpec *s = POOL_PTR(p, r);
        if (s->var_id == d->var) ds[k++] = s;     /* newest first */
        r = s->next;
    }
    while (k-- > 0 && !d->n_ent) {
        const uint32_t ne = ds[k]->n_entries;
        if (!(d->ent = dr_alloc(D, (ne + 1) * sizeof *d->ent))) return -1;
        if (!ds[k]->has_exprs) {
            const dvs_dist_entry_t *e = (const dvs_dist_entry_t *)(ds[k] + 1);
            for (uint32_t i = 0; i < ne; i++) {
                const uint64_t lo = (uint64_t)e[i].lo, hi = (uint64_t)e[i].hi;
                if (dr_entry(D, d, &lo, 64, 1, &hi, 64, 1, e[i].weight, e[i].is_per_value, ne))
                    return -1;
            }
            continue;
        }
        ex_val_t *x = dr_alloc(D, dist_spec_n_exprs(ds[k]) * sizeof *x);
        if (!x || dr_eval(D, ds[k], x)) return -1;
        if (x[0].w && dvs_bv_is_zero(x[0].l, x[0].w)) continue;
        const dvs_dist_entry_ex_t *e = (const dvs_dist_entry_ex_t *)(ds[k] + 1);
        for (uint32_t i = 0; i < ne; i++) {
            const ex_val_t *lo = &x[1 + 3 * i], *hi = lo + 1, *w = lo + 2;
            uint64_t wt = w->l[0];
            if (w->s && limb_bit(w->l, w->w - 1)) wt = 0;
            else for (uint32_t j = 1; j < n_limbs(w->w); j++) if (w->l[j]) wt = UINT32_MAX;
            if (wt > UINT32_MAX) wt = UINT32_MAX;
            if (dr_entry(D, d, lo->l, lo->w, lo->s, hi->l, hi->w, hi->s, (uint32_t)wt,
                         e[i].is_per_value, ne))
                return -1;
        }
    }
    return 0;
}

static fact_t dr_fact(uint32_t v, const uint64_t *lo, const uint64_t *hi) {
    fact_t f = { v, lo, hi };
    return f;
}

/* The settled facts and one more: kept when there is a solution. */
static int dr_try(draws_t *D, fact_t f) {
    D->f[D->n_f] = f;
    int rc = wide_try(D->h, D->h->wkeep, D->excl, D->f, D->n_f + 1, dr_rand(D) | 1, 0);
    if (rc == DVS_BB_SAT) D->n_f++;
    return rc;
}

/* Settle variable `d`: the value it has drawn, else other draws, else (a
 * dist) any value of an entry, its entries tried by weight, else nothing:
 * the solver picks. An undecided try counts as one that failed. 0, or -1. */
#define DRAW_TRIES 8
static int dr_settle(draws_t *D, draw_t *d) {
    const uint32_t nl = n_limbs(D->h->width[d->var]);
    d->done = 1;
    for (int t = 0; t < DRAW_TRIES; t++) {
        if (t) {
            if (!(d->val = dr_alloc(D, nl * sizeof *d->val))) return -1;
            if (dr_value(D, d)) return 0;
        }
        int rc = dr_try(D, dr_fact(d->var, d->val, NULL));
        if (rc == DVS_BB_SAT) return 0;
        if (rc == DVS_BB_ERROR) return -1;
    }
    for (;;) {
        uint64_t total = 0;
        for (uint32_t i = 0; i < d->n_ent; i++) total += d->ent[i].weight;
        if (!total) return 0;
        uint64_t roll = dr_rand(D) % total;
        uint32_t i = 0;
        while (roll >= d->ent[i].weight) roll -= d->ent[i++].weight;
        int rc = dr_try(D, dr_fact(d->var, d->ent[i].lo, d->ent[i].hi));
        if (rc == DVS_BB_SAT) return 0;
        if (rc == DVS_BB_ERROR) return -1;
        d->ent[i].weight = 0;
    }
}

/* The variables to draw, in order: randc ones, then those with a dist. */
static int dr_open(draws_t *D) {
    dvs_handle_t *h = D->h;
    const dvs_problem_t *p = h->p;
    D->d = dr_alloc(D, (h->n_vars + 1) * sizeof *D->d);
    D->f = dr_alloc(D, 2 * ((size_t)h->n_vars + 1) * sizeof *D->f);
    uint8_t *has = dr_alloc(D, h->n_vars + 1);   /* 1: a dist, 2: a late one */
    if (!D->d || !D->f || !has) return -1;
    for (dvs_expr_t r = p->n_dists ? p->dists_head : EXPR_NULL; r != EXPR_NULL;) {
        const DistSpec *ds = POOL_PTR(p, r);
        uint32_t one;
        if (ds->var_id >= h->n_vars || !h->declared[ds->var_id]) return -1;
        has[ds->var_id] |= ds->has_exprs && dvs_dist_rand_reads(p, ds, h->kind, &one, 1) ? 3 : 1;
        r = ds->next;
    }
    for (int randc = 1; randc >= 0; randc--)
        for (uint32_t v = 0; v < h->n_vars; v++) {
            if (!h->declared[v] || h->wcur[h->woff[v]]) continue;
            if (randc ? h->kind[v] != DVS_VAR_RANDC : h->kind[v] == DVS_VAR_RANDC || !has[v])
                continue;
            draw_t *d = &D->d[D->n_d++];
            d->var = v;
            d->randc = (uint8_t)randc;
            d->late = !randc && (has[v] & 2);
            if (!(d->val = dr_alloc(D, n_limbs(h->width[v]) * sizeof *d->val))) return -1;
        }
    return 0;
}

/* Pin the RAND variables d's dist reads to the model's values. Returns 1 when
 * one of them is still to be drawn itself, -1 on failure. */
static int dr_pin_reads(draws_t *D, const draw_t *d) {
    dvs_handle_t *h = D->h;
    const dvs_problem_t *p = h->p;
    uint32_t *rd = dr_alloc(D, (h->n_vars + 1) * sizeof *rd);
    uint8_t *seen = dr_alloc(D, h->n_vars + 1);
    if (!rd || !seen) return -1;
    for (int pin = 0; pin < 2; pin++)
        for (dvs_expr_t r = p->dists_head; r != EXPR_NULL;) {
            const DistSpec *ds = POOL_PTR(p, r);
            r = ds->next;
            if (ds->var_id != d->var || !ds->has_exprs) continue;
            uint32_t n = dvs_dist_rand_reads(p, ds, h->kind, rd, h->n_vars);
            for (uint32_t i = 0; i < n && i < h->n_vars; i++) {
                const uint32_t v = rd[i];
                if (!pin) {
                    for (uint32_t k = 0; k < D->n_d; k++)
                        if (D->d[k].var == v && !D->d[k].done) return 1;
                    continue;
                }
                int fixed = seen[v];
                seen[v] = 1;
                for (uint32_t k = 0; k < D->n_f && !fixed; k++)
                    fixed = D->f[k].var == v && !D->f[k].hi;
                if (fixed) continue;
                uint64_t *l = dr_alloc(D, n_limbs(h->width[v]) * sizeof *l);
                if (!l) return -1;
                if (h->width[v] > 64
                        ? dvs_bbsolver_value_wide(h->wbb, v, l, n_limbs(h->width[v])) != 0
                        : wide_value(h, v, D->seed, l) != 0)
                    return -1;
                D->f[D->n_f++] = dr_fact(v, l, NULL);
            }
        }
    return 0;
}

/* Solve with the randc and dist variables drawn. DVS_BB_*; on SAT the
 * handle's instance has the model. */
static int wide_drawn(dvs_handle_t *h, uint64_t seed, int same_pins) {
    draws_t Dv = { 0 }, *D = &Dv;
    D->h = h;
    D->seed = seed;
    D->rng = mix64(seed ^ 0x5851f42d4c957f2dull);
    int rc = DVS_BB_ERROR, held = 0, randc = 0;
    if (dr_open(D)) goto out;
    for (uint32_t v = 0; v < h->n_vars; v++) {
        held |= h->n_hist[v] != 0;
        randc |= h->declared[v] && h->kind[v] == DVS_VAR_RANDC;
    }
    /* A solution with every soft constraint and every value drawn is the
     * answer the steps below would reach, in one solve. */
    if (!same_pins || randc || !h->wkeep_ok) {
        memset(h->wkeep, 1, h->p->n_softs);
        h->wkeep_ok = 0;
    }
    uint32_t n = 0;
    int spent = 0;
    for (uint32_t i = 0; i < D->n_d; i++) {
        draw_t *d = &D->d[i];
        if (d->late) continue;
        if (!d->randc && dr_entries(D, d)) goto out;
        if (dr_value(D, d)) { spent |= d->randc; d->done = 1; continue; }
        D->f[n++] = dr_fact(d->var, d->val, NULL);
    }
    rc = spent ? DVS_BB_UNSAT : wide_try(h, h->wkeep, 0, D->f, n, seed, 0);
    if (rc == DVS_BB_SAT) {
        D->n_f = n;
        for (uint32_t i = 0; i < D->n_d; i++) D->d[i].done |= !D->d[i].late;
    } else {
        D->excl = held;
        if (!h->wkeep_ok) {
            rc = wide_try(h, h->wkeep, D->excl, NULL, 0, seed, 0);
            if (rc == DVS_BB_UNSAT && h->p->n_softs) {
                rc = wide_softs(h, D->excl, seed);
                if (rc == DVS_BB_SAT) rc = wide_try(h, h->wkeep, D->excl, NULL, 0, seed, 0);
            }
        } else {
            rc = wide_try(h, h->wkeep, D->excl, NULL, 0, seed, 0);
        }
        if (rc != DVS_BB_SAT) goto out;
        for (uint32_t i = 0; i < D->n_d; i++)
            if (!D->d[i].late && !D->d[i].done && dr_settle(D, &D->d[i])) {
                rc = DVS_BB_ERROR;
                goto out;
            }
    }
    h->wkeep_ok = !randc;
    /* The dists that read RAND values, each once what it reads is settled
     * (validate and compile refuse a cycle). */
    for (int more = 1; more;) {
        more = 0;
        for (uint32_t i = 0; i < D->n_d; i++) {
            draw_t *d = &D->d[i];
            if (d->done) continue;
            int w = dr_pin_reads(D, d);
            if (w > 0) continue;
            if (w < 0 || dr_entries(D, d)) { rc = DVS_BB_ERROR; goto out; }
            more = 1;
            d->done = 1;
            if (dr_value(D, d) == 0 && dr_settle(D, d)) { rc = DVS_BB_ERROR; goto out; }
        }
    }
out:
    while (D->mem) { mblk_t *b = D->mem->next; free(D->mem); D->mem = b; }
    return rc;
}

/* Hold the randc values of this call; a variable whose every value has come
 * up starts its next cycle. */
static void wide_hold(dvs_handle_t *h) {
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_RANDC) continue;
        if (h->n_hist[v] >= (uint64_t)h->hi[v] - (uint64_t)h->lo[v]) {
            h->n_hist[v] = 0;
            continue;
        }
        if (h->n_hist[v] == h->cap_hist[v]) {
            uint32_t cap = h->cap_hist[v] ? 2 * h->cap_hist[v] : 16;
            int64_t *n = realloc(h->hist[v], cap * sizeof *n);
            if (!n) { h->n_hist[v] = 0; continue; }
            h->hist[v] = n;
            h->cap_hist[v] = cap;
        }
        uint64_t x = h->wcur[h->woff[v] + 1];
        if (h->sgn[v] && h->width[v] < 64 && (x >> (h->width[v] - 1)) & 1) x |= ~0ull << h->width[v];
        h->hist[v][h->n_hist[v]++] = (int64_t)x;
    }
}

/* Solve a problem with a variable over 64 bits once, and write the RAND
 * values on OK. Without randc or a dist, a new instance is built when the
 * STATE values differ from those of the last one; otherwise the last one is
 * resampled. */
static int wide_solve(dvs_handle_t *h, const dvs_ref_t *refs, uint64_t seed) {
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v]) continue;
        if (h->kind[v] == DVS_VAR_RANDC && h->width[v] > 64) return DVS_RANDOMIZE_ERROR;
        uint64_t *k = &h->wcur[h->woff[v]];
        memset(k, 0, (h->woff[v + 1] - h->woff[v]) * sizeof *k);
        if (h->kind[v] != DVS_VAR_STATE || !refs[v].addr) continue;
        k[0] = 1;
        ref_read_limbs(&refs[v], k + 1, h->width[v]);
    }
    const size_t nk = h->woff[h->n_vars];
    if (!seed) seed = 0x9e3779b97f4a7c15ull;
    const int same = h->wrc != 0 && memcmp(h->wkey, h->wcur, nk * sizeof *h->wkey) == 0;
    if (h->wide_draw) {
        if (dvs_problem_dist_order(h->p, NULL, NULL, 0) < 0) return DVS_RANDOMIZE_ERROR;
        h->wrc = wide_drawn(h, seed, same);
        int held = 0;
        for (uint32_t v = 0; v < h->n_vars && h->wrc == DVS_BB_UNSAT; v++) {
            held |= h->n_hist[v] != 0;
            h->n_hist[v] = 0;
        }
        /* The randc cycle is over: the next one starts. */
        if (held) h->wrc = wide_drawn(h, seed, 0);
    } else if (same && h->wrc == DVS_BB_UNSAT) {
        return DVS_RANDOMIZE_UNSAT;
    } else if (same && h->wbb) {
        if (dvs_bbsolver_resample(h->wbb, seed) != 0) return DVS_RANDOMIZE_ERROR;
    } else {
        wide_drop(h);
        if (h->p->n_softs) memset(h->wkeep, 1, h->p->n_softs);
        h->wrc = wide_try(h, h->wkeep, 0, NULL, 0, seed, 1);
        if (h->wrc == DVS_BB_UNSAT && h->p->n_softs) {
            h->wrc = wide_softs(h, 0, seed);
            if (h->wrc == DVS_BB_SAT) h->wrc = wide_try(h, h->wkeep, 0, NULL, 0, seed, 1);
        }
    }
    if (h->wrc != DVS_BB_SAT && h->wrc != DVS_BB_UNSAT) {
        const int gave_up = h->wrc == DVS_BB_UNKNOWN;
        wide_drop(h);
        h->wrc = 0;
        h->wkeep_ok = 0;
        return gave_up ? DVS_RANDOMIZE_GAVE_UP : DVS_RANDOMIZE_ERROR;
    }
    memcpy(h->wkey, h->wcur, nk * sizeof *h->wkey);
    if (h->wrc == DVS_BB_UNSAT) return DVS_RANDOMIZE_UNSAT;
    /* Read every value before writing any: a ref may alias a STATE input. */
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v]) continue;
        if (h->kind[v] != DVS_VAR_RANDC && (h->kind[v] != DVS_VAR_RAND || !refs[v].addr)) continue;
        uint64_t *l = &h->wcur[h->woff[v] + 1];
        const uint32_t w = h->width[v];
        if (w > 64 ? dvs_bbsolver_value_wide(h->wbb, v, l, n_limbs(w)) != 0
                   : wide_value(h, v, seed, l) != 0)
            return DVS_RANDOMIZE_ERROR;
    }
    wide_hold(h);
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || !refs[v].addr) continue;
        if (h->kind[v] != DVS_VAR_RAND && h->kind[v] != DVS_VAR_RANDC) continue;
        ref_write_limbs(&refs[v], &h->wcur[h->woff[v] + 1], h->width[v], h->sgn[v]);
    }
    return DVS_RANDOMIZE_OK;
}

/* After a CDCL call: keep the clauses it used for the next call, or drop
 * them all. Kept whole they pile up with no bound, each call costing more
 * than the last; most sites learn only what one seed needs (`x != k`), and
 * keeping even the used ones gains nothing (scenario.dma_desc: they fire,
 * and the conflicts do not fall). A few learn a fact every call needs, and
 * dropped it is learnt again every call (memmap.nonoverlap_regions_8: 262
 * conflicts a call dropping, 1.4 keeping). So a site drops all by default
 * and, after a period of POLICY_CALLS calls with POLICY_MIN_CONFLICTS a
 * call or more, keeps for a period; it goes on keeping while the kept
 * clauses fire and a period has at most half the conflicts of the last
 * dropping one. A trial that fails waits twice as many periods for the
 * next. The decision reads only the calls so far, so the values stay a
 * function of the seeds. */
#define POLICY_CALLS         8u
#define POLICY_MIN_CONFLICTS 4u
#define POLICY_MAX_WAIT      64u
static void handle_settle(dvs_handle_t *h) {
    dvs_ctx_t *c = h->ctx;
    LCGCtx *lcg = c && !h->stale && dvs_solver_engine(c) == DVS_ENGINE_CDCL
                      ? (LCGCtx *)c->lcg : NULL;
    uint64_t conf = lcg ? lcg->n_analyses : 0;
    for (uint32_t i = 0; lcg && i < h->n_kept && i < lcg->clause_db.n_clauses; i++) {
        const Clause *cl = lcg->clause_db.clauses[i];
        h->fired |= cl && cl->last_used == lcg->clause_db.epoch;
    }
    h->sum += conf;
    if (++h->calls == POLICY_CALLS) {
        if (!h->keep) {
            h->ref = h->sum;
            if (h->wait) h->wait--;
            else h->keep = h->sum >= POLICY_CALLS * POLICY_MIN_CONFLICTS;
        } else if (h->fired && 2 * h->sum <= h->ref) {
            h->earned = 1;
        } else {
            h->backoff = h->earned ? 1 : h->backoff < POLICY_MAX_WAIT ? 2 * h->backoff : h->backoff;
            h->wait = h->backoff;
            h->keep = h->earned = 0;
        }
        h->calls = 0;
        h->sum = 0;
        h->fired = 0;
    }
    h->n_kept = 0;
    /* Kept under pins only for a call that pins the same (handle_open). A
     * relaxed soft constraint is a root bound (its assumption at 0) that the
     * next call, starting from every soft, does not have. */
    if (!lcg) return;
    uint32_t na = c->n_assumptions;
    int relaxed = na && !dvs_soft_all_active(c);
    if (h->keep && !relaxed) {
        /* The trail still holds this call's clause reasons; the next call's
         * reset drops them before any analysis reads one. */
        lcg_retain_used(lcg);
        h->n_kept = lcg->clause_db.n_clauses;
    } else {
        lcg_reset(lcg);
    }
}

dvs_tmpl_t *dvs_handle_tmpl(dvs_handle_t *h) {
    return h ? h->tmpl : NULL;
}

const dvs_problem_t *dvs_handle_problem(const dvs_handle_t *h) { return h->p; }

uint32_t dvs_handle_n_learnt(const dvs_handle_t *h) {
    return h->ctx ? lcg_n_clauses((const LCGCtx *)h->ctx->lcg) : 0;
}

uint64_t dvs_handle_n_conflicts(const dvs_handle_t *h) {
    return h->ctx ? h->ctx->conflict_count : 0;
}

/* Words of the policy at the head of a state export. */
#define STATE_HEAD 9

size_t dvs_handle_export_state(const dvs_handle_t *h, int64_t *buf, size_t cap) {
    int64_t head[STATE_HEAD] = { h->called ? dvs_handle_engine(h) : -1, h->keep, h->earned, h->fired,
                                 h->calls, (int64_t)h->sum, (int64_t)h->ref, h->wait,
                                 h->backoff };
    size_t n = 0;
#define PUT(x) do { if (n < cap) buf[n] = (x); n++; } while (0)
    for (uint32_t i = 0; i < STATE_HEAD; i++) PUT(head[i]);
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_RANDC) continue;
        PUT(h->n_hist[v]);
        for (uint32_t k = 0; k < h->n_hist[v]; k++) PUT(h->hist[v][k]);
    }
    /* The context's tier verdicts, its length first; a stale context goes. */
    const dvs_ctx_t *c = h->ctx && !h->stale && h->compile_rc == DVS_COMPILE_OK ? h->ctx : NULL;
    size_t nt = c ? dvs_search_export_tiers(c, NULL, 0) : 0;
    PUT((int64_t)nt);
    if (nt && n + nt <= cap) dvs_search_export_tiers(c, buf + n, nt);
    n += nt;
    /* The pins the clauses were learnt under, then the clauses. */
    if (nt) {
        PUT(h->pins_bad ? 0 : h->n_pins);
        for (uint32_t k = 0; !h->pins_bad && k < 2 * h->n_pins; k++) PUT(h->pins[k]);
    }
    const LCGCtx *lcg = c && !h->pins_bad ? (const LCGCtx *)c->lcg : NULL;
    for (uint32_t i = 0; lcg && i < lcg->clause_db.n_clauses; i++) {
        const Clause *cl = lcg->clause_db.clauses[i];
        if (!cl) continue;
        const Literal *l = (const Literal *)(cl + 1);
        {   /* A wide literal's bound is an offset into this ctx's word
             * table: not portable, so such clauses are not exported. */
            uint32_t j = 0;
            while (j < cl->n_lits && !(l[j].lflags & LIT_WIDE)) j++;
            if (j < cl->n_lits) continue;
        }
        PUT(cl->n_lits);
        PUT(cl->lbd);
        for (uint32_t j = 0; j < cl->n_lits; j++) {
            PUT((int64_t)l[j].var_id * 2 + l[j].is_lb);
            PUT(l[j].bound);
        }
    }
#undef PUT
    return n;
}

int dvs_handle_import_state(dvs_handle_t *h, const int64_t *buf, size_t n) {
    if (h->ctx || h->called || n < STATE_HEAD) return -1;
    /* Recompiled, the problem goes back to the engine its compile chose,
     * unless a search had given up and moved it to bitblast. */
    if (buf[0] == DVS_ENGINE_BITBLAST) h->engine = DVS_ENGINE_BITBLAST;
    h->called = buf[0] >= 0;
    h->keep = (uint8_t)buf[1];
    h->earned = (uint8_t)buf[2];
    h->fired = (uint8_t)buf[3];
    h->calls = (uint32_t)buf[4];
    h->sum = (uint64_t)buf[5];
    h->ref = (uint64_t)buf[6];
    h->wait = (uint32_t)buf[7];
    h->backoff = (uint32_t)buf[8];
    size_t i = STATE_HEAD;
    for (uint32_t v = 0; v < h->n_vars; v++) {
        if (!h->declared[v] || h->kind[v] != DVS_VAR_RANDC) continue;
        if (i >= n || (uint64_t)buf[i] > n - i - 1) return -1;
        uint32_t nh = (uint32_t)buf[i++];
        int64_t *x = malloc((nh ? nh : 1) * sizeof *x);
        if (!x) return -1;
        memcpy(x, buf + i, nh * sizeof *x);
        free(h->hist[v]);
        h->hist[v] = x;
        h->n_hist[v] = h->cap_hist[v] = nh;
        i += nh;
    }
    if (i >= n || (uint64_t)buf[i] > n - i - 1) return -1;
    size_t nt = (size_t)buf[i++];
    if (!nt) return i == n ? 0 : -1;
    /* Compile now (excluding the randc histories), load the tier verdicts,
     * and add the kept clauses as lcg_retain_used left them, from an epoch
     * now ended. */
    if (handle_open(h, 0) != 0 || h->compile_rc != DVS_COMPILE_OK
            || dvs_search_import_tiers(h->ctx, buf + i, nt) != 0
            || dvs_search_lcg_open(h->ctx) != 0)
        return -1;
    i += nt;
    if (i >= n || (uint64_t)buf[i] > (n - i - 1) / 2 || (uint64_t)buf[i] > h->n_vars) return -1;
    h->n_pins = (uint32_t)buf[i++];
    free(h->pins);
    h->pins = malloc((2 * (size_t)h->n_vars + 1) * sizeof *h->pins);
    if (!h->pins) return -1;
    memcpy(h->pins, buf + i, 2 * (size_t)h->n_pins * sizeof *h->pins);
    h->pins_bad = 0;
    i += 2 * (size_t)h->n_pins;
    LCGCtx *lcg = (LCGCtx *)h->ctx->lcg;
    Literal lits[MAX_CLAUSE_LITS];
    while (i < n) {
        uint64_t nl = (uint64_t)buf[i++];
        if (nl == 0 || nl > MAX_CLAUSE_LITS || n - i < 2 * nl + 1) return -1;
        uint32_t lbd = (uint32_t)buf[i++];
        for (uint32_t j = 0; j < nl; j++, i += 2) {
            uint64_t vk = (uint64_t)buf[i];
            if (vk / 2 >= h->ctx->n_vars) return -1;
            lits[j] = (Literal){ .var_id = (uint32_t)(vk / 2), .is_lb = (uint8_t)(vk & 1u),
                                 .bound = buf[i + 1] };
        }
        if (clause_db_add(&lcg->clause_db, (uint32_t)nl, lits, lbd) == UINT32_MAX) return -1;
    }
    lcg->clause_db.epoch++;
    h->n_kept = lcg->clause_db.n_clauses;
    return 0;
}

dvs_shapes_t **dvs_handle_shapes(dvs_handle_t *h) { return &h->shapes; }

uint32_t dvs_handle_export(const dvs_handle_t *h, uint32_t k) {
    return k < h->p->n_exports ? h->exports[k] : NO_EXPORT;
}

uint32_t dvs_handle_array_export(const dvs_handle_t *h, uint32_t k) {
    return k < h->p->n_array_exports ? h->aexports[k] : NO_EXPORT;
}

uint32_t dvs_handle_array_import(const dvs_handle_t *h, uint32_t array_id) {
    const dvs_problem_t *p = h ? h->p : NULL;
    for (dvs_expr_t r = p && p->n_arrays ? p->arrays_head : EXPR_NULL; r != EXPR_NULL;) {
        const ArraySpec *a = POOL_PTR(p, r);
        if (a->array_id == array_id)
            return a->import_spec == EXPR_NULL
                       ? DVS_NO_IMPORT
                       : ((const ArrayImportSpec *)POOL_PTR(p, a->import_spec))->export_index;
        r = a->next;
    }
    return DVS_NO_IMPORT;
}

uint32_t dvs_handle_n_slots(const dvs_handle_t *h) {
    return h ? h->p->n_slots : 0;
}

uint32_t dvs_handle_n_arrays(const dvs_handle_t *h) {
    return h && h->tmpl ? dvs_tmpl_n_arrays(h->tmpl) : 0;
}

static int randomize(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *modes,
                     uint64_t seed);

static int randomize_arrays(dvs_handle_t *h, const dvs_ref_t *refs,
                            const dvs_array_ref_t *arrays, const uint32_t *modes,
                            uint64_t seed) {
    if (!h || !h->tmpl) return randomize(h, refs, modes, seed);
    /* An import array is another object's: dvs_randomize_parts() alone */
    if ((h->n_vars && !refs) || modes || h->aimports) return DVS_RANDOMIZE_ERROR;
    for (uint32_t v = 0; v < h->n_vars; v++)
        if (refs[v].addr && !ref_bytes(&refs[v])) return DVS_RANDOMIZE_ERROR;
    h->called = 1;
    return dvs_tmpl_randomize(h->tmpl, refs, h->n_vars, arrays, seed);
}

static int randomize_sizes(dvs_handle_t *h, const dvs_ref_t *refs, uint32_t *sizes,
                           uint64_t seed) {
    if (!h || (h->n_vars && !refs) || h->aimports) return DVS_RANDOMIZE_ERROR;
    if (!h->tmpl) return DVS_RANDOMIZE_OK;
    for (uint32_t v = 0; v < h->n_vars; v++)
        if (refs[v].addr && !ref_bytes(&refs[v])) return DVS_RANDOMIZE_ERROR;
    h->called = 1;
    return dvs_tmpl_randomize_sizes(h->tmpl, refs, h->n_vars, sizes, seed);
}

static int randomize(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *modes,
                     uint64_t seed) {
    /* A part with slots is solved by dvs_randomize_parts() alone. */
    if (!h || h->tmpl || h->p->n_slots || (h->n_vars && !refs) || modes)
        return DVS_RANDOMIZE_ERROR;
    for (uint32_t v = 0; v < h->n_vars; v++)
        if (refs[v].addr && !ref_bytes(&refs[v])) return DVS_RANDOMIZE_ERROR;
    h->called = 1;
    if (h->wide) return wide_solve(h, refs, seed);

    for (int attempt = 0;; attempt++) {
        int rc = solve_once(h, refs, seed);
        /* A search that ran out of its budget goes the same way: bit-blast
         * may decide it. For good, as the next call would likely spend the
         * budget (seconds) again. */
        if (rc == RANDOMIZE_PINNED
                || (rc == DVS_RANDOMIZE_GAVE_UP && h->engine == DVS_ENGINE_AUTO
                    && dvs_solver_engine(h->ctx) == DVS_ENGINE_CDCL)) {
            /* From now on every call: the context goes. */
            dvs_solver_free(h->ctx);
            h->ctx = NULL;
            if (wide_setup(h)) return DVS_RANDOMIZE_ERROR;
            h->wide = 1;
            return wide_solve(h, refs, seed);
        }
        if (rc != DVS_RANDOMIZE_UNSAT || attempt) {
            if (rc == DVS_RANDOMIZE_OK) write_back(h, refs);
            handle_settle(h);
            return rc;
        }
        int held = 0;
        for (uint32_t v = 0; v < h->n_vars; v++) {
            held |= h->n_hist[v] != 0;
            h->n_hist[v] = 0;
        }
        if (!held) return rc;
        h->stale = 1;
    }
}

static int run(int kind, dvs_handle_t *h, const dvs_ref_t *refs, uint32_t *sizes,
               const dvs_array_ref_t *arrays, const uint32_t *modes, uint64_t seed) {
    return kind == DVS_CAP_SIZES    ? randomize_sizes(h, refs, sizes, seed)
           : kind == DVS_CAP_ARRAYS ? randomize_arrays(h, refs, arrays, modes, seed)
                                    : randomize(h, refs, modes, seed);
}

/* A call of `kind` on a handle, recorded when the handle is and the call is
 * not made by another (DVS_CAPTURE). */
static int recorded(int kind, dvs_handle_t *h, const dvs_ref_t *refs, uint32_t *sizes,
                    const dvs_array_ref_t *arrays, const uint32_t *modes, uint64_t seed) {
    uint32_t n_arrays = 0;
    uint8_t *elem_bytes = NULL;
    if ((kind == DVS_CAP_SIZES && sizes) || (kind == DVS_CAP_ARRAYS && arrays)) {
        n_arrays = dvs_handle_n_arrays(h);
        elem_bytes = dvs_capture_elem_bytes(h);
    }
    dvs_capbuf_t b;
    dvs_capture_begin(&b, h->cap_id, kind, modes != NULL, seed, refs, h->n_vars, sizes, arrays, elem_bytes,
                      n_arrays);
    int rc = run(kind, h, refs, sizes, arrays, modes, seed);
    dvs_capture_end(&b, kind, rc, refs, h->n_vars, sizes, arrays, elem_bytes, n_arrays);
    free(elem_bytes);
    return rc;
}

static int call(int kind, dvs_handle_t *h, const dvs_ref_t *refs, uint32_t *sizes,
                const dvs_array_ref_t *arrays, const uint32_t *modes, uint64_t seed) {
    int rc = dvs_capture_enter() && h && h->cap_id
                 ? recorded(kind, h, refs, sizes, arrays, modes, seed)
                 : run(kind, h, refs, sizes, arrays, modes, seed);
    dvs_capture_leave();
    return rc;
}

int dvs_randomize(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *modes,
                  uint64_t seed) {
    return call(DVS_CAP_RANDOMIZE, h, refs, NULL, NULL, modes, seed);
}

int dvs_randomize_sizes(dvs_handle_t *h, const dvs_ref_t *refs, uint32_t *sizes,
                        uint64_t seed) {
    return call(DVS_CAP_SIZES, h, refs, sizes, NULL, NULL, seed);
}

int dvs_randomize_arrays(dvs_handle_t *h, const dvs_ref_t *refs,
                         const dvs_array_ref_t *arrays, const uint32_t *modes,
                         uint64_t seed) {
    return call(DVS_CAP_ARRAYS, h, refs, NULL, arrays, modes, seed);
}

uint32_t dvs_handle_cap_id(const dvs_handle_t *h) { return h ? h->cap_id : 0; }

/* ------------------------------------------------------------------ */
/* dvs_explain_unsat                                                    */
/* ------------------------------------------------------------------ */

uint32_t dvs_handle_n_constraints(const dvs_handle_t *h) { return h ? h->n_user : 0; }

/* Keep, of the newest-first constraint list at *head, those keep[] marks;
 * others, presolve's among them, go. */
static void keep_only(dvs_problem_t *p, dvs_expr_t *head, uint32_t *count,
                      const uint8_t *keep, uint32_t n_user) {
    dvs_expr_t *link = head;
    uint32_t n = 0;
    for (dvs_expr_t r = *head; r != EXPR_NULL;) {
        ConstraintSpec *c = POOL_PTR(p, r);
        dvs_expr_t next = c->next;
        if (c->constraint_id >= 1 && c->constraint_id <= n_user && keep[c->constraint_id]) {
            *link = r;
            link = &c->next;
            n++;
        }
        r = next;
    }
    *link = EXPR_NULL;
    *count = n;
}

/* A failed call's arguments, in copies a probe writes: RAND and RANDC
 * values, sizes and array elements. keep[id]: constraint id is kept. */
typedef struct {
    int kind;
    const uint32_t *sizes;  /* the caller's, copied to sz by each probe */
    dvs_ref_t *r;
    uint64_t *vals;
    uint32_t *sz;
    dvs_array_ref_t *ar;
    uint8_t *keep;
} call_copy_t;

static void copy_free(call_copy_t *c, uint32_t n_arrays) {
    for (uint32_t a = 0; c->ar && a < n_arrays; a++) free(c->ar[a].data);
    free(c->keep);
    free(c->ar);
    free(c->sz);
    free(c->vals);
    free(c->r);
}

/* Copy a call's arguments, every constraint kept; 0 on success. */
static int copy_init(call_copy_t *c, const dvs_handle_t *h, const dvs_ref_t *refs,
                     const uint32_t *sizes, const dvs_array_ref_t *arrays) {
    const uint32_t n_arrays = h->p->n_arrays;
    c->kind = arrays ? DVS_CAP_ARRAYS : sizes ? DVS_CAP_SIZES : DVS_CAP_RANDOMIZE;
    c->sizes = sizes;
    c->r = malloc((h->n_vars ? h->n_vars : 1) * sizeof *c->r);
    /* 64-bit limbs of the copied values: a DVS_REF_WORDS ref is over one */
    size_t nl = 0;
    for (uint32_t v = 0; v < h->n_vars; v++) nl += (ref_bytes(&refs[v]) + 7) / 8;
    c->vals = calloc(nl ? nl : 1, sizeof *c->vals);
    c->sz = malloc((n_arrays ? n_arrays : 1) * sizeof *c->sz);
    c->ar = calloc(n_arrays ? n_arrays : 1, sizeof *c->ar);
    c->keep = malloc(h->n_user + 1);
    uint8_t *eb = arrays ? dvs_capture_elem_bytes(h) : NULL;
    int rc = -1;
    if (!c->r || !c->vals || !c->sz || !c->ar || !c->keep || (arrays && !eb)) goto out;
    memset(c->keep, 1, h->n_user + 1);
    nl = 0;
    for (uint32_t v = 0; v < h->n_vars; v++) {
        c->r[v] = refs[v];
        if (!refs[v].addr || !h->declared[v] || h->kind[v] == DVS_VAR_STATE) continue;
        if (!ref_bytes(&refs[v])) goto out;
        memcpy(&c->vals[nl], refs[v].addr, ref_bytes(&refs[v]));
        c->r[v].addr = &c->vals[nl];
        nl += (ref_bytes(&refs[v]) + 7) / 8;
    }
    for (uint32_t a = 0; arrays && a < n_arrays; a++) {
        c->ar[a].n_elems = arrays[a].n_elems;
        size_t bytes = (size_t)arrays[a].n_elems * (eb[a] ? eb[a] : 1);
        if (!bytes) continue;
        if (!(c->ar[a].data = malloc(bytes))) goto out;
        memcpy(c->ar[a].data, arrays[a].data, bytes);
    }
    rc = 0;
out:
    free(eb);
    if (rc) copy_free(c, n_arrays);
    return rc;
}

/* What copying and compiling a problem costs, per byte of its image, beside
 * the solve's own charge (measured: about 46 ns). */
#define PROBE_WORK_PER_BYTE 2u

/* The call c copies on a new handle of h's problem with only the
 * constraints c->keep marks, and variable `var` (UINT32_MAX: none) in
 * [lo, hi]. Nothing of the caller's is written. */
static int probe_in(const dvs_handle_t *h, call_copy_t *c, uint64_t seed, uint32_t var,
                    int64_t lo, int64_t hi) {
    const size_t size = sizeof(dvs_problem_t) + h->p->pool.used;
    dvs_problem_t *p = malloc(size);
    if (!p) return DVS_RANDOMIZE_ERROR;
    memcpy(p, h->p, size);
    p->pool.capacity = p->pool.used;
    p->next_constraint_id = h->n_user;
    keep_only(p, &p->constraints_head, &p->n_constraints, c->keep, h->n_user);
    for (dvs_expr_t r = p->n_foreachs ? p->foreachs_head : EXPR_NULL; r != EXPR_NULL;) {
        ForeachSpec *fe = POOL_PTR(p, r);
        keep_only(p, &fe->constraints_head, &fe->n_constraints, c->keep, h->n_user);
        r = fe->next;
    }
    for (dvs_expr_t r = p->vars_head; r != EXPR_NULL;) {
        VarSpec *vs = POOL_PTR(p, r);
        if (vs->var_id == var) {
            vs->lo = lo;
            vs->hi = hi;
        }
        r = vs->next;
    }
    dvs_handle_t *ph = handle_new(p, size, 0);
    free(p);
    if (!ph) return DVS_RANDOMIZE_ERROR;
    if (h->engine != DVS_ENGINE_AUTO) dvs_handle_set_engine(ph, h->engine);
    dvs_work_charge(PROBE_WORK_PER_BYTE * (uint64_t)size);
    if (c->sizes) memcpy(c->sz, c->sizes, h->p->n_arrays * sizeof *c->sz);
    int rc = run(c->kind, ph, c->r, c->sizes ? c->sz : NULL,
                 c->kind == DVS_CAP_ARRAYS ? c->ar : NULL, NULL, seed);
    dvs_handle_free(ph);
    return rc;
}

static int probe(const dvs_handle_t *h, call_copy_t *c, uint64_t seed) {
    return probe_in(h, c, seed, UINT32_MAX, 0, 0);
}

/* A budget of `ms` as the work this thread may have done when it is spent; 0:
 * no limit. Counted, not timed, so an explanation is the same on every run. */
static uint64_t budget_end(uint32_t ms) {
    return ms ? dvs_work_charged() + (uint64_t)ms * DVS_WORK_PER_MS : 0;
}
static int spent(uint64_t end) { return end && dvs_work_charged() > end; }

int dvs_explain_unsat(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *sizes,
                      const dvs_array_ref_t *arrays, uint64_t seed, uint32_t budget_ms,
                      uint32_t *ids, uint32_t *n_ids) {
    if (n_ids) *n_ids = 0;
    call_copy_t c;
    if (!h || (h->n_user && !ids) || !n_ids || (h->n_vars && !refs) || h->p->n_slots
            || copy_init(&c, h, refs, sizes, arrays))
        return DVS_EXPLAIN_ERROR;
    int res = DVS_EXPLAIN_ERROR;
    uint8_t *used = calloc(h->n_user + 1, 1);  /* in a conflict found */
    if (!used) goto out;
    const uint64_t end = budget_end(budget_ms);
    dvs_capture_enter();  /* the probes' calls are not recorded */
    int rc = probe(h, &c, seed);
    if (rc != DVS_RANDOMIZE_UNSAT) {
        res = DVS_EXPLAIN_NOT_UNSAT;
    } else {
        /* Each conflict by deletion over the constraints not in one found
         * before, while those still cannot all hold. A constraint stays if
         * the rest are satisfiable without it, or if that could not be
         * decided (the set stays unsatisfiable, though perhaps not
         * minimal). TOO_LARGE is satisfiable: a solution whose random size
         * is too large. */
        res = DVS_EXPLAIN_MINIMAL;
        for (;;) {
            int out_of_time = 0;
            for (uint32_t id = 1; id <= h->n_user; id++) {
                if (!c.keep[id]) continue;
                if (spent(end)) {
                    res = DVS_EXPLAIN_PARTIAL;
                    out_of_time = 1;
                    break;
                }
                c.keep[id] = 0;
                rc = probe(h, &c, seed);
                if (rc == DVS_RANDOMIZE_UNSAT) continue;
                c.keep[id] = 1;
                if (rc != DVS_RANDOMIZE_OK && rc != DVS_RANDOMIZE_TOO_LARGE)
                    res = DVS_EXPLAIN_PARTIAL;
            }
            if (*n_ids) ids[(*n_ids)++] = 0;  /* between two conflicts */
            const uint32_t first = *n_ids;
            for (uint32_t id = 1; id <= h->n_user; id++) {
                if (!c.keep[id]) continue;
                ids[(*n_ids)++] = id;
                used[id] = 1;
            }
            /* An empty conflict: none of the constraints left can hold (as
             * for the first, then no set can) */
            if (*n_ids == first) {
                if (first) (*n_ids)--;
                break;
            }
            if (out_of_time) break;
            for (uint32_t id = 1; id <= h->n_user; id++) c.keep[id] = !used[id];
            if (spent(end) || probe(h, &c, seed) != DVS_RANDOMIZE_UNSAT)
                break;
        }
    }
    dvs_capture_leave();
out:
    free(used);
    copy_free(&c, h->p->n_arrays);
    return res;
}

int dvs_explain_range(dvs_handle_t *h, const dvs_ref_t *refs, const uint32_t *sizes,
                      const dvs_array_ref_t *arrays, uint64_t seed, uint32_t budget_ms,
                      const uint32_t *ids, uint32_t n_ids, uint32_t var, int64_t *lo,
                      int64_t *hi) {
    const VarSpec *vs = NULL;
    for (dvs_expr_t r = h ? h->p->vars_head : EXPR_NULL; r != EXPR_NULL;) {
        if (((const VarSpec *)POOL_PTR(h->p, r))->var_id == var) vs = POOL_PTR(h->p, r);
        r = ((const VarSpec *)POOL_PTR(h->p, r))->next;
    }
    call_copy_t c;
    if (!vs || vs->kind != DVS_VAR_RAND || vs->width > 64 || (vs->width == 64 && !vs->is_signed)
            || (n_ids && !ids) || !lo || !hi || (h->n_vars && !refs) || h->p->n_slots
            || !refs[var].addr || copy_init(&c, h, refs, sizes, arrays))
        return DVS_RANDOMIZE_ERROR;
    int rc = DVS_RANDOMIZE_ERROR;
    memset(c.keep, 0, h->n_user + 1);
    for (uint32_t i = 0; i < n_ids; i++) {
        if (ids[i] < 1 || ids[i] > h->n_user) goto out;
        c.keep[ids[i]] = 1;
    }
    const uint64_t end = budget_end(budget_ms);
    dvs_capture_enter();
    rc = probe(h, &c, seed);
    if (rc == DVS_RANDOMIZE_OK) {
        /* Values as offsets from the variable's lower bound, so the halving
         * is in unsigned arithmetic. Each probe narrows the bound to the
         * side not yet ruled out; a value it finds is the new nearest. On a
         * probe that gives up, or past the budget, the bounds stop where
         * they are: wider than the range, but none of it excluded. */
        const uint64_t base = (uint64_t)vs->lo, top = (uint64_t)vs->hi - base;
        const dvs_ref_t *rf = &c.r[var];
        const uint64_t found = (uint64_t)ref_read(rf, ref_bytes(rf)) - base;
        uint64_t least = found, from = 0;  /* none below `from`; `from` is exact once at least */
        while (from < least && !spent(end)) {
            const uint64_t mid = from + (least - from) / 2;
            int r = probe_in(h, &c, seed, var, (int64_t)(base + from), (int64_t)(base + mid));
            if (r == DVS_RANDOMIZE_OK)
                least = (uint64_t)ref_read(rf, ref_bytes(rf)) - base;
            else if (r == DVS_RANDOMIZE_UNSAT)
                from = mid + 1;
            else
                break;
        }
        uint64_t most = found, to = top;  /* none above `to`, exact once at most */
        while (most < to && !spent(end)) {
            const uint64_t mid = to - (to - most) / 2;
            int r = probe_in(h, &c, seed, var, (int64_t)(base + mid), (int64_t)(base + to));
            if (r == DVS_RANDOMIZE_OK)
                most = (uint64_t)ref_read(rf, ref_bytes(rf)) - base;
            else if (r == DVS_RANDOMIZE_UNSAT)
                to = mid - 1;
            else
                break;
        }
        *lo = (int64_t)(base + from);
        *hi = (int64_t)(base + to);
    }
    dvs_capture_leave();
out:
    copy_free(&c, h->p->n_arrays);
    return rc;
}
