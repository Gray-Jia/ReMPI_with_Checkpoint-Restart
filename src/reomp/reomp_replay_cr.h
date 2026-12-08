#ifndef REOMP_REPLAY_CR_H_
#define REOMP_REPLAY_CR_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void reomp_replay_cr_init(int control, size_t num_locks);
void reomp_replay_cr_finalize();
void reomp_replay_cr_on_mpi_init(int rank);

void reomp_replay_cr_wait_if_paused();
void reomp_replay_cr_on_gate_in();
void reomp_replay_cr_on_gate_out();
void reomp_replay_cr_on_reduce_begin();
void reomp_replay_cr_on_reduce_end();

int reomp_replay_cr_request_checkpoint(const char* reason);
int reomp_replay_cr_request_checkpoint_version(int version, const char* reason);
int reomp_replay_cr_restore();
int reomp_replay_cr_restore_version(int version);

#ifdef __cplusplus
}
#endif

#endif
