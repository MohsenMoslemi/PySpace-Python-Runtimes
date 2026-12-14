#ifndef PYSPACE_EXECUTION_CANCEL_H
#define PYSPACE_EXECUTION_CANCEL_H

#include <stdatomic.h>
#include <stdint.h>

typedef struct {
    atomic_uint_fast64_t generation;
    atomic_uint_fast64_t active_generation;
    atomic_int sticky_cancelled;
} PySpaceExecutionCancelState;

#define PYSPACE_EXECUTION_CANCEL_STATE_INIT \
    { ATOMIC_VAR_INIT(0), ATOMIC_VAR_INIT(0), ATOMIC_VAR_INIT(0) }

/* Start a fresh execution baseline. A concurrent cancellation either remains
 * sticky or changes generation after this snapshot and is therefore visible. */
static inline void pyspace_execution_cancel_prepare(PySpaceExecutionCancelState *state) {
    atomic_store(&state->sticky_cancelled, 0);
    uint_fast64_t generation = atomic_load(&state->generation);
    atomic_store(&state->active_generation, generation);
}

/* Never waits for the GIL or execution mutex. */
static inline void pyspace_execution_cancel_request(PySpaceExecutionCancelState *state) {
    atomic_fetch_add(&state->generation, 1);
    atomic_store(&state->sticky_cancelled, 1);
}

static inline int pyspace_execution_cancelled(const PySpaceExecutionCancelState *state) {
    return atomic_load(&state->sticky_cancelled) != 0 ||
           atomic_load(&state->generation) != atomic_load(&state->active_generation);
}

#endif
