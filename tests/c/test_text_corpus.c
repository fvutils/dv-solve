/*
 * test_text_corpus.c -- round-trip a directory of problem images (*.bin, as
 * Verilator's generated code embeds them) through the text form, and
 * measure it.
 *
 *   test_text_corpus DIR [--measure OUT.md] [--solve N]
 *
 * For every image: print it (with synthetic names, a file table, and a
 * location and source per constraint, and again with no metadata), parse
 * the text, print the parsed image: the texts must match, and the parsed
 * image must validate as the original does. It reports which images come
 * back byte for byte, and with --solve, for up to N images without arrays or
 * parts, that dvs_randomize() gives the original and the parsed image the
 * same values for the same seeds. --measure writes sizes and times.
 */
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dvs_builder.h"
#include "dvs_problem.h"
#include "dv_solve.h"

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static int dcmp(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static int u64cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static int scmp(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static char *print(const dvs_problem_t *p, size_t size, const dvs_text_meta_t *m, size_t *len,
                   char *why, size_t whylen) {
    if (dvs_problem_write_text(p, size, m, NULL, 0, len, why, whylen)) return NULL;
    char *s = malloc(*len + 1);
    if (s && dvs_problem_write_text(p, size, m, s, *len + 1, len, why, whylen)) {
        free(s);
        return NULL;
    }
    return s;
}

/* Verilator's hex array source: "0x44U, " per byte (values under 10 as
 * "7U, "), 8 a line, 4 spaces of indent. */
static size_t hex_array_chars(const uint8_t *img, size_t n) {
    size_t c = 0;
    for (size_t i = 0; i < n; i++) c += (img[i] < 10 ? 2 : 5) + 2;
    return c + (n + 7) / 8 * 4;
}

/* A walk of every constraint spec: for synthetic metadata. */
static uint32_t cons_specs(const dvs_problem_t *p, dvs_expr_t *out, uint32_t cap) {
    const uint8_t *pool = (const uint8_t *)&p->pool;
    uint32_t n = 0;
    dvs_expr_t heads[2] = { p->constraints_head, p->softs_head };
    uint32_t counts[2] = { p->n_constraints, p->n_softs };
    for (int l = 0; l < 2; l++) {
        uint32_t i = 0;
        for (dvs_expr_t r = heads[l]; r != EXPR_NULL && i < counts[l] && n < cap; i++) {
            out[n++] = r;
            r = *(const dvs_expr_t *)(pool + r);
        }
    }
    uint32_t fi = 0;
    for (dvs_expr_t f = p->n_foreachs ? p->foreachs_head : EXPR_NULL;
            f != EXPR_NULL && fi < p->n_foreachs; fi++) {
        const ForeachSpec *fe = (const ForeachSpec *)(pool + f);
        dvs_expr_t h2[2] = { fe->constraints_head, fe->softs_head };
        uint32_t c2[2] = { fe->n_constraints, fe->n_softs };
        for (int l = 0; l < 2; l++) {
            uint32_t i = 0;
            for (dvs_expr_t r = h2[l]; r != EXPR_NULL && i < c2[l] && n < cap; i++) {
                out[n++] = r;
                r = *(const dvs_expr_t *)(pool + r);
            }
        }
        f = fe->next;
    }
    return n;
}

/* ---- structural comparison: the live allocations of two images, paired by
 * a walk of their structure, are equal with references mapped ---- */
typedef struct {
    const dvs_problem_t *p;
    const uint8_t       *pool;
    uint32_t            *at, *size;   /* live allocations in walk order */
    uint32_t             n, cap;
    uint8_t             *seen;        /* by slot */
} walk_t;

static int w_add(walk_t *w, dvs_expr_t r, uint32_t size) {
    uint32_t s = (r - (uint32_t)sizeof(dvs_pool_t)) / 8;
    if (w->seen[s]) return 0;
    w->seen[s] = 1;
    if (w->n == w->cap) {
        w->cap = w->cap ? w->cap * 2 : 256;
        w->at = realloc(w->at, w->cap * sizeof *w->at);
        w->size = realloc(w->size, w->cap * sizeof *w->size);
    }
    w->at[w->n] = r; w->size[w->n] = size; w->n++;
    return 1;
}
static void w_node(walk_t *w, dvs_expr_t r) {
    if (r == EXPR_NULL) return;
    image_node_t in;
    uint64_t avail = (uint64_t)sizeof(dvs_pool_t) + w->p->pool.used - r;
    if (dvs_image_node(w->pool + r, avail, &in) || !w_add(w, r, (uint32_t)in.size)) return;
    for (uint32_t i = 0; i < in.n_kids; i++) w_node(w, in.kids[i]);
    for (uint64_t i = 0; i < in.n_more; i++) w_node(w, in.more[i]);
}
#define W_LIST(w, head, count, T, SIZE, BODY) do { uint32_t i_ = 0; \
    for (dvs_expr_t r = (head); r != EXPR_NULL && i_ < (count); i_++) { \
        const T *it = (const T *)((w)->pool + r); w_add(w, r, (SIZE)); BODY; r = it->next; } \
} while (0)
static void w_dists(walk_t *w, dvs_expr_t head, uint32_t count) {
    W_LIST(w, head, count, DistSpec, (uint32_t)(sizeof(DistSpec) + it->n_entries * dist_spec_entry_size(it)), {
        w_node(w, it->index);
        for (uint32_t k = 0; it->has_exprs && k < dist_spec_n_exprs(it); k++)
            w_node(w, dist_spec_expr(it, k));
    });
}
static void w_befores(walk_t *w, dvs_expr_t head, uint32_t count) {
    W_LIST(w, head, count, BeforeSpec, sizeof(BeforeSpec), {
        if (!(it->lhs & DVS_ARRAY_MEMBER_BIT)) w_node(w, it->lhs);
        if (!(it->rhs & DVS_ARRAY_MEMBER_BIT)) w_node(w, it->rhs);
    });
}
static void w_image(walk_t *w, const dvs_problem_t *p) {
    memset(w, 0, sizeof *w);
    w->p = p;
    w->pool = (const uint8_t *)&p->pool;
    w->seen = calloc(p->pool.used / 8 + 2, 1);
    W_LIST(w, p->vars_head, p->n_vars, VarSpec, sizeof(VarSpec), {});
    W_LIST(w, p->constraints_head, p->n_constraints, ConstraintSpec, sizeof(ConstraintSpec),
           w_node(w, it->root));
    W_LIST(w, p->softs_head, p->n_softs, SoftSpec, sizeof(SoftSpec), w_node(w, it->root));
    W_LIST(w, p->sources_head, p->n_sources, SourceSpec, (uint32_t)(sizeof(SourceSpec) + 4 * it->n_vars), {});
    W_LIST(w, p->allDiff_head, p->n_alldiffs, AllDiffSpec, (uint32_t)(sizeof(AllDiffSpec) + 4 * it->n_vars), {});
    w_dists(w, p->dists_head, p->n_dists);
    W_LIST(w, p->arrays_head, p->n_arrays, ArraySpec, sizeof(ArraySpec), {
        if (it->import_spec != EXPR_NULL) {
            const ArrayImportSpec *im = (const ArrayImportSpec *)(w->pool + it->import_spec);
            w_add(w, it->import_spec, (uint32_t)(sizeof *im + 4 * im->n_path));
        }
    });
    W_LIST(w, p->array_exports_head, p->n_array_exports, ArrayExportSpec, sizeof(ArrayExportSpec), {});
    W_LIST(w, p->exports_head, p->n_exports, ExportSpec, sizeof(ExportSpec), {});
    W_LIST(w, p->imports_head, p->n_imports, ImportSpec, (uint32_t)(sizeof(ImportSpec) + 4 * it->n_path), {});
    w_befores(w, p->befores_head, p->n_befores);
    W_LIST(w, p->foreachs_head, p->n_foreachs, ForeachSpec, sizeof(ForeachSpec), {
        W_LIST(w, it->constraints_head, it->n_constraints, ConstraintSpec, sizeof(ConstraintSpec),
               w_node(w, it->root));
        W_LIST(w, it->softs_head, it->n_softs, SoftSpec, sizeof(SoftSpec), w_node(w, it->root));
        w_dists(w, it->dists_head, it->n_dists);
        w_befores(w, it->befores_head, it->n_befores);
    });
}
static void w_free(walk_t *w) { free(w->at); free(w->size); free(w->seen); }

/* 1 when a and b are equal but for dead nodes and pool order: the walks
 * pair up, and each pair's words are equal, references mapped through the
 * pairing. *in_order: the pairing keeps pool order (b is a with its dead
 * nodes squeezed out). *dead: bytes of a no record reaches. */
static int struct_equal(const dvs_problem_t *a, const dvs_problem_t *b, int *in_order,
                        uint64_t *dead) {
    walk_t wa, wb;
    w_image(&wa, a);
    w_image(&wb, b);
    int ok = wa.n == wb.n && a->n_vars == b->n_vars && a->flags == b->flags
          && a->n_slots == b->n_slots;
    uint32_t *map = calloc(a->pool.used / 8 + 2, sizeof *map);
    uint64_t live = 0;
    for (uint32_t i = 0; i < wa.n; i++) live += (wa.size[i] + 7u) & ~7u;
    *dead = a->pool.used > live ? a->pool.used - live : 0;
    *in_order = ok;
    uint64_t *pairs = malloc((wa.n + 1) * sizeof *pairs);
    for (uint32_t i = 0; ok && i < wa.n; i++) {
        map[(wa.at[i] - sizeof(dvs_pool_t)) / 8] = wb.at[i] + 1;
        pairs[i] = (uint64_t)wa.at[i] << 32 | wb.at[i];
    }
    if (ok) {
        qsort(pairs, wa.n, sizeof *pairs, u64cmp);
        for (uint32_t i = 1; i < wa.n; i++)
            if ((uint32_t)pairs[i] < (uint32_t)pairs[i - 1]) *in_order = 0;
    }
    free(pairs);
    for (uint32_t i = 0; ok && i < wa.n; i++) {
        if (wa.size[i] != wb.size[i]) { ok = 0; break; }
        const uint32_t *x = (const uint32_t *)(wa.pool + wa.at[i]);
        const uint32_t *y = (const uint32_t *)(wb.pool + wb.at[i]);
        for (uint32_t k = 0; k < wa.size[i] / 4; k++) {
            if (x[k] == y[k]) continue;
            uint32_t s = x[k] >= sizeof(dvs_pool_t) && x[k] % 8 == 0 && x[k] < a->pool.used + 16
                       ? (x[k] - (uint32_t)sizeof(dvs_pool_t)) / 8 : UINT32_MAX;
            if (s == UINT32_MAX || map[s] != y[k] + 1) { ok = 0; break; }
        }
    }
    if (!ok) *in_order = 0;
    free(map);
    w_free(&wa);
    w_free(&wb);
    return ok;
}

/* dvs_randomize() both images with the same seeds; 1 if they agree. */
static int same_solves(const dvs_problem_t *a, size_t sa, const dvs_problem_t *b, size_t sb,
                       int *skipped) {
    *skipped = 1;
    if (a->n_arrays || a->n_slots || a->n_imports || a->n_exports) return 1;
    uint32_t nv = a->n_vars;
    dvs_handle_t *ha = dvs_handle_new(a, sa), *hb = dvs_handle_new(b, sb);
    int ok = 1;
    if (!ha || !hb) { ok = !ha && !hb; goto done; }
    dvs_ref_t *ra = calloc(nv + 1, sizeof *ra), *rb = calloc(nv + 1, sizeof *rb);
    uint32_t *wa = calloc((size_t)nv * 4 + 1, sizeof *wa), *wb = calloc((size_t)nv * 4 + 1, sizeof *wb);
    uint32_t *wid = calloc(nv + 1, sizeof *wid);
    const uint8_t *pool = (const uint8_t *)&a->pool;
    uint32_t i = 0;
    for (dvs_expr_t r = a->vars_head; r != EXPR_NULL && i < nv; i++) {
        const VarSpec *v = (const VarSpec *)(pool + r);
        if (v->var_id < nv) wid[v->var_id] = v->width;
        r = v->next;
    }
    int wide = 0;
    for (i = 0; i < nv; i++) if (wid[i] > 128) wide = 1;
    if (wide) { ok = 1; goto free_refs; }
    *skipped = 0;
    for (i = 0; i < nv; i++) {
        ra[i] = (dvs_ref_t){ wa + 4 * i, wid[i], 0, DVS_REF_WORDS, 0 };
        rb[i] = (dvs_ref_t){ wb + 4 * i, wid[i], 0, DVS_REF_WORDS, 0 };
    }
    for (uint64_t seed = 1; seed <= 3 && ok; seed++) {
        memset(wa, 0, (size_t)nv * 16); memset(wb, 0, (size_t)nv * 16);
        int x = dvs_randomize(ha, ra, NULL, seed), y = dvs_randomize(hb, rb, NULL, seed);
        ok = x == y && !memcmp(wa, wb, (size_t)nv * 16);
    }
free_refs:
    free(ra); free(rb); free(wa); free(wb); free(wid);
done:
    if (ha) dvs_handle_free(ha);
    if (hb) dvs_handle_free(hb);
    return ok;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s DIR [--measure OUT.md] [--solve N]\n", argv[0]);
        return 2;
    }
    const char *dir = argv[1], *measure = NULL;
    int solve_max = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--measure") && i + 1 < argc) measure = argv[++i];
        else if (!strcmp(argv[i], "--solve") && i + 1 < argc) solve_max = atoi(argv[++i]);
    }
    DIR *d = opendir(dir);
    if (!d) { perror(dir); return 2; }
    char **names = NULL;
    size_t n_names = 0, cap = 0;
    for (struct dirent *e; (e = readdir(d));) {
        size_t l = strlen(e->d_name);
        if (l < 5 || strcmp(e->d_name + l - 4, ".bin")) continue;
        if (n_names == cap) { cap = cap ? cap * 2 : 1024; names = realloc(names, cap * sizeof *names); }
        names[n_names++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, n_names, sizeof *names, scmp);

    dvs_builder_t *b = dvs_builder_create(0, NULL);
    double *t_parse = calloc(n_names + 1, sizeof *t_parse), *t_print = calloc(n_names + 1, sizeof *t_print);
    size_t *s_img = calloc(n_names + 1, sizeof *s_img), *s_text = calloc(n_names + 1, sizeof *s_text);
    size_t tot_img = 0, tot_text = 0, tot_text_meta = 0, tot_hex = 0;
    size_t n_struct = 0, n_in_order = 0;
    uint64_t tot_dead = 0;
    size_t n_ok = 0, n_fail = 0, n_bytes_same = 0, n_solved = 0, n_solve_bad = 0, n_skip_invalid = 0;
    size_t big_img = 0, big_text = 0;
    double big_parse = 0, big_print = 0;
    const char *big_name = "";
    char why[512];
    for (size_t k = 0; k < n_names; k++) {
        char path[4096];
        snprintf(path, sizeof path, "%s/%s", dir, names[k]);
        FILE *f = fopen(path, "rb");
        if (!f) { perror(path); n_fail++; continue; }
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint64_t *buf = malloc((size_t)sz + 8);
        size_t got = fread(buf, 1, (size_t)sz, f);
        fclose(f);
        if (got != (size_t)sz) { n_fail++; free(buf); continue; }
        /* A format-7 image (the corpus was captured then) is a format-8 one:
         * 8 only added the header flag DVS_PROBLEM_F_SOFT_ITER. */
        if (sz >= 8 && ((uint32_t *)buf)[1] == 7) ((uint32_t *)buf)[1] = DVS_PROBLEM_FORMAT_VERSION;
        const dvs_problem_t *p = (const dvs_problem_t *)buf;
        size_t size = (size_t)sz;
        int fail = 0;
        char w0[256];
        int v0 = dvs_problem_validate(p, w0, sizeof w0);
        if (v0) n_skip_invalid++;

        /* synthetic metadata */
        uint32_t nv = p->n_vars, na = p->n_arrays;
        char **vn = calloc(nv + 1, sizeof *vn), **an = calloc(na + 1, sizeof *an);
        for (uint32_t i = 0; i < nv; i++) {
            vn[i] = malloc(32);
            snprintf(vn[i], 32, i % 7 == 3 ? "obj.f%u" : "x%u", i);
        }
        for (uint32_t i = 0; i < na; i++) { an[i] = malloc(32); snprintf(an[i], 32, "arr%u", i); }
        uint32_t ncap = p->n_constraints + p->n_softs + 64;
        for (uint32_t fi = 0; fi < p->n_foreachs; fi++) ncap += 0;
        dvs_expr_t *specs = calloc(ncap * 4 + 1, sizeof *specs);
        uint32_t nc = cons_specs(p, specs, ncap * 4);
        dvs_text_cons_t *cons = calloc(nc + 1, sizeof *cons);
        char (*srcs)[48] = calloc(nc + 1, sizeof *srcs);
        for (uint32_t i = 0; i < nc; i++) {
            snprintf(srcs[i], sizeof srcs[i], "c%u: x > %u; // \"q\"", i, i);
            cons[i] = (dvs_text_cons_t){ .spec = specs[i], .file = i % 3 == 2 ? 1 : 0,
                                         .line = 10 + i, .source = srcs[i] };
        }
        const char *files[2] = { "test_regress/t/t_site.v", "test_regress/t/t_base.svh" };
        dvs_text_meta_t meta = { .var_names = (const char *const *)vn, .n_var_names = nv,
                                 .array_names = (const char *const *)an, .n_array_names = na,
                                 .files = files, .n_files = 2, .line = 7,
                                 .cons = cons, .n_cons = nc };

        for (int with_meta = 0; with_meta < 2 && !fail; with_meta++) {
            const dvs_text_meta_t *m = with_meta ? &meta : NULL;
            size_t len = 0;
            double t0 = now_us();
            char *t1 = print(p, size, m, &len, why, sizeof why);
            double tp = now_us() - t0;
            if (!t1) { printf("FAIL %s: print: %s\n", names[k], why); fail = 1; break; }
            /* parse: the best of 3, as the runtime parses once per site */
            dvs_problem_t *p2 = NULL;
            size_t size2 = 0;
            dvs_text_meta_t *m2 = NULL;
            double best = 1e30;
            for (int rep = 0; rep < (with_meta ? 1 : 3); rep++) {
                if (p2) { dvs_builder_free_problem(b, p2, size2); dvs_text_meta_free(m2); }
                double s0 = now_us();
                p2 = dvs_problem_parse_text(b, t1, len, &size2, &m2, why, sizeof why);
                double dt = now_us() - s0;
                if (dt < best) best = dt;
                if (!p2) break;
            }
            if (!p2) { printf("FAIL %s: parse: %s\n", names[k], why); free(t1); fail = 1; break; }
            size_t len2 = 0;
            char *t2 = print(p2, size2, m2, &len2, why, sizeof why);
            if (!t2 || len2 != len || memcmp(t1, t2, len)) {
                printf("FAIL %s: the reprint differs%s\n", names[k], with_meta ? " (metadata)" : "");
                fail = 1;
            }
            char w2[256];
            int v2 = dvs_problem_validate(p2, w2, sizeof w2);
            if (v2 != v0) {
                printf("FAIL %s: validate %d (%s) vs parsed %d (%s)\n", names[k], v0, w0, v2, w2);
                fail = 1;
            }
            if (with_meta && m2) {
                if (m2->n_cons != nc || m2->line != 7 || m2->n_files != 2) {
                    printf("FAIL %s: metadata differs\n", names[k]);
                    fail = 1;
                }
            }
            if (!with_meta) {
                int same = size2 == size && !memcmp(p, p2, size);
                if (same) n_bytes_same++;
                int in_order = 0;
                uint64_t dead = 0;
                if (struct_equal(p, p2, &in_order, &dead)) n_struct++;
                else { printf("FAIL %s: not structurally equal\n", names[k]); fail = 1; }
                n_in_order += in_order;
                tot_dead += dead;
                if (!same)
                    printf("BYTES %s: the parsed image differs (%zu vs %zu bytes; %llu dead bytes; %s)\n",
                           names[k], size, size2, (unsigned long long)dead,
                           in_order ? "same order" : "other order");
                tot_img += size; tot_text += len; tot_hex += hex_array_chars((const uint8_t *)p, size);
                t_parse[k] = best; t_print[k] = tp;
                s_img[k] = size; s_text[k] = len;
                if (size > big_img) {
                    big_img = size; big_text = len; big_parse = best; big_print = tp;
                    big_name = names[k];
                }
                if ((int)n_solved < solve_max && !same && !v0) {
                    int skipped;
                    if (!same_solves(p, size, p2, size2, &skipped)) {
                        printf("SOLVE %s: the parsed image solves differently\n", names[k]);
                        n_solve_bad++;
                    }
                    if (!skipped) n_solved++;
                }
            } else {
                tot_text_meta += len;
            }
            free(t1); free(t2);
            dvs_text_meta_free(m2);
            dvs_builder_free_problem(b, p2, size2);
        }
        for (uint32_t i = 0; i < nv; i++) free(vn[i]);
        for (uint32_t i = 0; i < na; i++) free(an[i]);
        free(vn); free(an); free(specs); free(cons); free(srcs);
        free(buf);
        if (fail) n_fail++; else n_ok++;
    }
    /* solve check over images that came back byte for byte too, when asked:
     * trivially the same, so only the differing ones above count */
    printf("text corpus: %zu images, %zu round-trip, %zu fail; %zu byte-identical; "
           "%zu invalid originals (round-tripped anyway)\n",
           n_names, n_ok, n_fail, n_bytes_same, n_skip_invalid);
    printf("structure: %zu equal but for dead nodes and order; %zu in the original's order; "
           "dead bytes %llu of %zu image bytes\n", n_struct, n_in_order,
           (unsigned long long)tot_dead, tot_img);
    if (solve_max) printf("solve check: %zu non-identical images solved, %zu differ\n",
                          n_solved, n_solve_bad);
    if (measure && n_names) {
        double *sp = malloc(n_names * sizeof *sp), *sr = malloc(n_names * sizeof *sr);
        memcpy(sp, t_parse, n_names * sizeof *sp);
        memcpy(sr, t_print, n_names * sizeof *sr);
        qsort(sp, n_names, sizeof *sp, dcmp);
        qsort(sr, n_names, sizeof *sr, dcmp);
        double sum_p = 0, sum_r = 0;
        for (size_t i = 0; i < n_names; i++) { sum_p += sp[i]; sum_r += sr[i]; }
        size_t p99 = (size_t)(0.99 * (double)(n_names - 1) + 0.5);
        FILE *o = fopen(measure, "w");
        if (o) {
            fprintf(o, "# dv-solve text form: corpus measurements\n\n");
            fprintf(o, "%zu format-7 images from `corpus/images` (Verilator's randomization tests).\n"
                       "Text printed without metadata (names v<id>, no locations): the corpus has no\n"
                       "names, and its location/source arrays came out empty.\n\n", n_names);
            fprintf(o, "## Round trip\n\n"
                       "- print(parse(print(img))) == print(img), and the parsed image validates as the\n"
                       "  original does: %zu of %zu (%zu failures), with and without metadata.\n"
                       "- Structurally equal (every live allocation equal, references mapped): %zu.\n"
                       "- Byte-identical: %zu. Same pool order once dead nodes are dropped: %zu; the rest\n"
                       "  were built with operands out of text order.\n",
                    n_ok, n_names, n_fail, n_struct, n_bytes_same, n_in_order);
            if (solve_max)
                fprintf(o, "- dvs_randomize, seeds 1..3, on %zu non-identical images without arrays or\n"
                           "  parts: %zu differ.\n", n_solved, n_solve_bad);
            fprintf(o, "\n## Size\n\n| | bytes | per image (mean) | vs image |\n|---|---:|---:|---:|\n");
            fprintf(o, "| image | %zu | %.0f | 1.00 |\n", tot_img, (double)tot_img / n_names);
            fprintf(o, "| hex array source (Verilator's `0x44U, ` form) | %zu | %.0f | %.2f |\n",
                    tot_hex, (double)tot_hex / n_names, (double)tot_hex / tot_img);
            fprintf(o, "| text, no metadata | %zu | %.0f | %.2f |\n", tot_text,
                    (double)tot_text / n_names, (double)tot_text / tot_img);
            fprintf(o, "| text, synthetic metadata (names, file table, `@LINE \"source\"` per constraint) "
                       "| %zu | %.0f | %.2f |\n\n", tot_text_meta, (double)tot_text_meta / n_names,
                    (double)tot_text_meta / tot_img);
            fprintf(o, "Dead nodes (built, then reached by no record) are %llu of the %zu image "
                       "bytes (%.1f%%): the text drops them.\n\n", (unsigned long long)tot_dead, tot_img,
                    100.0 * (double)tot_dead / (double)tot_img);
            fprintf(o, "Text is %.1f%% of the hex array source (%.1fx smaller).\n\n",
                    100.0 * (double)tot_text / (double)tot_hex, (double)tot_hex / (double)tot_text);
            fprintf(o, "## Time (Release build, one core; parse = best of 3 per image, with a reused builder)\n\n");
            fprintf(o, "| | median | p99 | max | mean | total |\n|---|---:|---:|---:|---:|---:|\n");
            fprintf(o, "| parse (us) | %.1f | %.1f | %.1f | %.1f | %.0f |\n", sp[n_names / 2], sp[p99],
                    sp[n_names - 1], sum_p / n_names, sum_p);
            fprintf(o, "| print (us) | %.1f | %.1f | %.1f | %.1f | %.0f |\n\n", sr[n_names / 2], sr[p99],
                    sr[n_names - 1], sum_r / n_names, sum_r);
            fprintf(o, "Largest image: `%s`, %zu bytes, %zu bytes of text: parse %.1f us, print %.1f us "
                       "(%.1f MB/s parse).\n", big_name, big_img, big_text, big_parse, big_print,
                    big_parse > 0 ? (double)big_text / big_parse : 0.0);
            fprintf(o, "\nThe largest images:\n\n| image | bytes | text bytes | parse (us) | print (us) |\n"
                       "|---|---:|---:|---:|---:|\n");
            for (int top = 0; top < 6; top++) {
                size_t bi = 0;
                for (size_t i = 1; i < n_names; i++) if (s_img[i] > s_img[bi]) bi = i;
                if (!s_img[bi]) break;
                fprintf(o, "| `%s` | %zu | %zu | %.1f | %.1f |\n", names[bi], s_img[bi], s_text[bi],
                        t_parse[bi], t_print[bi]);
                s_img[bi] = 0;
            }
            fclose(o);
        }
        free(sp); free(sr);
    }
    for (size_t k = 0; k < n_names; k++) free(names[k]);
    free(names); free(t_parse); free(t_print); free(s_img); free(s_text);
    dvs_builder_destroy(b);
    return n_fail || n_solve_bad ? 1 : 0;
}
