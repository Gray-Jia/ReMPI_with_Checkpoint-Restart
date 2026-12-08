#ifndef REMPI_CR_H
#define REMPI_CR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* All ranks in MPI_COMM_WORLD call these at the same application safe point. */
int rempi_checkpoint(const char *name, int version);
int rempi_restart(const char *name, int version);
int rempi_cr_enabled(void);
int rempi_checkpoint_available(const char *name, int version);
/* Backend workers use PMPI and never contribute to the application's log. */
void rempi_cr_exclude_thread(void);

#ifdef __cplusplus
}

struct rempi_replay_cursor {
  uint64_t chunk_offset;
  uint32_t event_index;
  uint32_t repetitions;
};

void rempi_cr_configure();
bool rempi_cr_restart_pending();
extern thread_local bool rempi_internal_thread;
#endif

#endif
