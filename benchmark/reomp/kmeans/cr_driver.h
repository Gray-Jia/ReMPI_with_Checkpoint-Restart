// =============================================================================
// cr_driver.h ¨C Unified checkpoint/restart driver for kmeans
// =============================================================================
// Supports four CR modes via compile-time defines:
//   -DVELOC_AND_REOMP_CR  : VELOC (app state) + ReOMP (record/replay) together
//   -DVELOC_CR            : VELOC standalone checkpoint/restart
//   -DREOMP_CR            : ReOMP record/replay with companion .dat files
//   (none)                : no CR
// =============================================================================

#ifndef CR_DRIVER_H_
#define CR_DRIVER_H_

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Common application checkpoint state --------------------------------
typedef struct {
    float  *clusters_data;   // flattened [nclusters][nfeatures]
    int    *membership;      // [npoints]
    int     nclusters;
    int     nfeatures;
    int     npoints;
    int     loop;            // current iteration
    float   delta;           // current delta
} cr_app_state_t;

// ---- Public API --------------------------------------------------------

// Initialize CR subsystem.
// rank: process rank, cfg_file: VELOC config (VELOC modes only)
int  cr_drv_init(int rank, const char *cfg_file);

// Finalize CR subsystem.
void cr_drv_finalize(void);

// Save a checkpoint at the given version.
// In VELOC modes: registers + checkpoints application state via VELOC.
// In ReOMP modes: saves app data to companion file, triggers ReOMP checkpoint.
// In VELOC_AND_REOMP_CR: does both.
int  cr_drv_checkpoint(int version, const char *reason, const cr_app_state_t *state);

// Test if a restart checkpoint is available. Returns version if found, -1 otherwise.
int  cr_drv_restart_test(void);

// Restore from checkpoint at version.
// In VELOC modes: VELOC_Recover_mem restores registered memory in-place.
// In ReOMP modes: loads from companion .dat file.
// Caller must ensure the application buffers are already allocated before calling.
int  cr_drv_restore(int version, cr_app_state_t *state);

// Register application working buffers with VELOC for in-place recovery.
// Must be called after allocating clusters and membership, before any checkpoint/restore.
int  cr_drv_protect(float *clusters_data, int *membership,
                     int nclusters, int nfeatures, int npoints);

// Returns 1 if current run is a restore run, 0 otherwise.
int  cr_drv_is_restore(void);

// ---- Mode detection ----------------------------------------------------
#if defined(VELOC_AND_REOMP_CR)
  #define CR_MODE_NAME "VELOC+REOMP"
#elif defined(VELOC_CR)
  #define CR_MODE_NAME "VELOC"
#elif defined(REOMP_CR)
  #define CR_MODE_NAME "REOMP"
#else
  #define CR_MODE_NAME "NONE"
#endif

#ifdef __cplusplus
}
#endif

#endif // CR_DRIVER_H_
