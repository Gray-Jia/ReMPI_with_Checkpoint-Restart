#ifndef REOMP_GATE_TID_H_
#define REOMP_GATE_TID_H_

#include "reomp_gate.h"
#include "reomp_config.h"

size_t reomp_gate_tid_get_num_locks();
int reomp_gate_tid_get_current_tid();
int reomp_gate_tid_get_nest_num();
int reomp_gate_tid_get_replay_thread_num();
int reomp_gate_tid_set_shared_offset(long offset);
long reomp_gate_tid_get_shared_offset();
int reomp_gate_tid_get_record_path(char *buf, size_t buf_len);
void reomp_gate_tid_import_state(int replay_thread_num_in,
								 int current_tid_in,
								 int nest_num_in,
								 long shared_offset);


#endif

