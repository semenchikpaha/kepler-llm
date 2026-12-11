// par.h — small persistent parallel-for pool for the CPU forward pass.
//
// The GEMV pool in qfmt_gemv.c parallelises matrix rows. The recurrent state and
// attention, however, are parallel over heads with a per-head sequential scan;
// this pool runs those tasks. It is deliberately tiny (static striding, one
// job at a time, no nesting) so the order inside each task stays under the
// caller's control.
#ifndef KLLM_PAR_H
#define KLLM_PAR_H

// Number of workers including the caller. Reads KLLM_THREADS, otherwise the
// online CPU count capped at 8.
int par_threads(void);

// Run fn(arg, i) for i in [0, n). Blocks until all indices are done. The
// caller participates. Not reentrant: do not call par_run from inside fn.
void par_run(int n, void (*fn)(void *, int), void *arg);

// Index of the calling worker in [0, par_threads()) during par_run. Use it to
// pick a per-thread scratch buffer.
int par_tid(void);

#endif
