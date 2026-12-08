#ifndef REOMP_GATE_CLOCK_H_
#define REOMP_GATE_CLOCK_H_

#include "reomp_gate.h"
#include "reomp_config.h"

size_t reomp_gate_clock_get_num_locks();
int reomp_gate_clock_get_current_tid();
int reomp_gate_clock_get_nest_num(int tid);
int reomp_gate_clock_get_current_clock(size_t lock_id);
int reomp_gate_clock_get_scheduling_clock(size_t lock_id);
int reomp_gate_clock_set_file_offset(int tid, long offset);
long reomp_gate_clock_get_file_offset(int tid);
int reomp_gate_clock_get_record_path(int tid, char *buf, size_t buf_len);

void reomp_gate_clock_import_state(int current_tid,
								   const int *nest_num,
								   const int *current_clocks,
								   const int *scheduling_clocks,
								   size_t nthreads,
								   size_t nlocks);


#endif

