/*
 * dvs_relate.h -- conflicts between constraints that relate variables.
 *
 * Bounds say what one variable can be, not how two compare. `y == z` with
 * `y != z`, or `y < x` with `x == y`, leaves every bound where it was: the
 * search refutes the pair one value at a time (2^w conflicts), and bounds
 * propagation of the second climbs one value a round. Yet the pair's own
 * domain, what y - z may be, is empty as soon as both are known.
 *
 * This keeps that domain for the hard constraints that hold unconditionally:
 *
 *   x == y + c   puts x and y in one class at a fixed distance (mod 2^width);
 *   x <= y, <    an edge between two (class, distance) points. The points of
 *                a cycle of edges are equal, which merges classes;
 *   x != y       checked against the classes.
 *
 * A conflict is: two distances in one class, a strict edge on a cycle, or
 * `!=` between equal points. The cost does not depend on the width.
 *
 * Relations under a condition (`p => y == z`, an arm of an or, an ite) are
 * recorded with the 0/1 variable that decides them, its guard, and judged by a
 * propagator (dvs_relprop.c): it takes the relations whose guard is set, fails
 * when they contradict each other, and sets the guards they decide, naming the
 * guards it used. One exists only where a condition can matter: on a loop of
 * relations with a guarded one in it (dvs_relate_watch).
 *
 * Unconditional relations are collected at compile and at each incremental add, and go with
 * the checkpoint scope they came in. Equality merging (var_alias) and the
 * negative-cycle check (dvs_diffcycle.h) are built once, at compile, and see
 * no later add. The classes are only consulted when a new relation joins two
 * variables that relations already connect: nothing else can close a conflict.
 */
#ifndef INCLUDED_DVS_RELATE_H
#define INCLUDED_DVS_RELATE_H

#include <stdint.h>
#include "dvs_ctx.h"

struct dvs_ctx_s;

typedef enum { DVS_REL_EQ, DVS_REL_NE, DVS_REL_LE, DVS_REL_LT } dvs_rel_kind_t;

typedef struct dvs_rel_s {
    uint32_t a, b;       /* DVS_REL_KEY of the variables                     */
    uint64_t c;          /* EQ, NE: a == b + c (mod 2^width); else 0         */
    uint32_t width;      /* of both variables                                */
    uint32_t guard;      /* the variable that decides it; EXPR_NULL: holds   */
    uint8_t  kind;       /* dvs_rel_kind_t                                   */
    uint8_t  is_signed;  /* LE, LT: the order                                */
    uint8_t  neg;        /* it holds when the guard is 0, not when it is 1   */
    uint8_t  both;       /* and fails otherwise (guard <-> relation)         */
    uint32_t disj;       /* an arm of this DisjClause, else EXPR_NULL. The
                          * clause compares the variables itself: the arm has
                          * a guard only once dvs_relate_watch needs one.    */
    uint32_t arm;
} dvs_rel_t;
#define DVS_REL_UNOPENED 0xFFFFFFFEu   /* guard of an arm that has none yet  */

/** A variable as relations name it. A split wide variable's id is also its
 *  lowest limb's, and the two are different values. */
#define DVS_REL_KEY(var, whole) (2u * (var) + ((whole) ? 1u : 0u))

/** Record a relation stated in the current scope. Losing one (no memory) only
 *  loses its conflicts. */
void dvs_relate_add(struct dvs_ctx_s *ctx, const dvs_rel_t *r);

/** Look for a conflict among the unconditional ones, if relations added since the last call may have closed
 *  one. 1 when the recorded relations have no solution; ctx->rel_conflict
 *  then stays set until the scope that closed it is restored. */
int dvs_relate_check(struct dvs_ctx_s *ctx);

/** Forget every relation but the first n, and the guards of theirs that are
 *  not among the first n_vars variables (a checkpoint restore; 0: all). */
void dvs_relate_truncate(struct dvs_ctx_s *ctx, uint32_t n, uint32_t n_vars);

void dvs_relate_free(struct dvs_ctx_s *ctx);

/** Add the propagator for guarded relations, if some lie on a loop and
 *  relations added since the last call may have closed one. It takes over from
 *  the one before. Call with the new relations' propagators in place. 0, or -1
 *  on allocation failure. */
int dvs_relate_watch(struct dvs_ctx_s *ctx);

/** Give the marked arms of DisjClause `disj` guards g[] (g <-> the arm) and add
 *  the clause over them; `disj` stays, for the bounds and the value picker.
 *  0, or -1 when out of room (dvs_compile.c). */
int dvs_relate_open_disj(struct dvs_ctx_s *ctx, uint32_t disj, const uint8_t *arms, uint32_t *g);

struct Propagator;
/** Whether p is that propagator. It only draws consequences of propagators
 *  already there, so it removes no solution they keep. */
int prop_is_relate(const struct Propagator *p);
PropResult dvs_relprop_fire(struct Propagator *self, struct dvs_ctx_s *ctx);

#endif /* INCLUDED_DVS_RELATE_H */
