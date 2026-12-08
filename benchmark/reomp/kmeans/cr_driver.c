// =============================================================================
// cr_driver.c ¨C Implementation of unified checkpoint/restart driver
// =============================================================================

#include "cr_driver.h"
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <stdint.h>

// =========================================================================
// Common: app-state companion file I/O
// =========================================================================

static const char *g_app_ckpt_dir = "reomp_app_ckpt";

static void ensure_app_ckpt_dir(void) {
#ifdef _WIN32
    mkdir(g_app_ckpt_dir);
#else
    mkdir(g_app_ckpt_dir, 0755);
#endif
}

static void make_app_ckpt_path(char *buf, size_t bufsz, int version) {
    snprintf(buf, bufsz, "%s/kmeans_app_ckpt_v%d.dat", g_app_ckpt_dir, version);
}

int cr_drv_app_save(const cr_app_state_t *state, int version) {
    ensure_app_ckpt_dir();
    char path[512];
    make_app_ckpt_path(path, sizeof(path), version);

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "[CR] ERROR: cannot open app ckpt for write: %s\n", path);
        return -1;
    }

    uint32_t header[5];
    header[0] = (uint32_t)state->nclusters;
    header[1] = (uint32_t)state->nfeatures;
    header[2] = (uint32_t)state->npoints;
    header[3] = (uint32_t)state->loop;
    header[4] = 0x4B4D4541;
    if (fwrite(header, sizeof(uint32_t), 5, fp) != 5) goto fail;

    float delta = state->delta;
    if (fwrite(&delta, sizeof(float), 1, fp) != 1) goto fail;

    size_t csize = (size_t)state->nclusters * (size_t)state->nfeatures;
    if (fwrite(state->clusters_data, sizeof(float), csize, fp) != csize) goto fail;
    if (fwrite(state->membership, sizeof(int), (size_t)state->npoints, fp) != (size_t)state->npoints) goto fail;

    fclose(fp);
    printf("[CR] App state saved: version=%d loop=%d delta=%.6f ncl=%d npts=%d\n",
           version, state->loop, state->delta, state->nclusters, state->npoints);
    return 0;

fail:
    fprintf(stderr, "[CR] ERROR: write failed for app ckpt\n");
    fclose(fp);
    return -1;
}

int cr_drv_app_load(int version, cr_app_state_t *state) {
    char path[512];
    make_app_ckpt_path(path, sizeof(path), version);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        make_app_ckpt_path(path, sizeof(path), 0);
        fp = fopen(path, "rb");
        if (!fp) {
            fprintf(stderr, "[CR] No app checkpoint found (v%d)\n", version);
            return -1;
        }
    }

    uint32_t header[5];
    if (fread(header, sizeof(uint32_t), 5, fp) != 5 || header[4] != 0x4B4D4541) {
        fprintf(stderr, "[CR] ERROR: corrupt app ckpt header\n");
        fclose(fp);
        return -1;
    }

    state->nclusters = (int)header[0];
    state->nfeatures = (int)header[1];
    state->npoints   = (int)header[2];
    state->loop      = (int)header[3];

    if (fread(&state->delta, sizeof(float), 1, fp) != 1) { fclose(fp); return -1; }

    size_t csize = (size_t)state->nclusters * (size_t)state->nfeatures;
    state->clusters_data = (float *)malloc(csize * sizeof(float));
    state->membership    = (int *)malloc((size_t)state->npoints * sizeof(int));
    if (!state->clusters_data || !state->membership) {
        free(state->clusters_data); free(state->membership);
        fclose(fp); return -1;
    }

    if (fread(state->clusters_data, sizeof(float), csize, fp) != csize) goto fail;
    if (fread(state->membership, sizeof(int), (size_t)state->npoints, fp) != (size_t)state->npoints) goto fail;

    fclose(fp);
    printf("[CR] App state loaded: version=%d loop=%d delta=%.6f ncl=%d npts=%d\n",
           version, state->loop, state->delta, state->nclusters, state->npoints);
    return 0;

fail:
    fprintf(stderr, "[CR] ERROR: read failed for app ckpt\n");
    free(state->clusters_data); free(state->membership);
    state->clusters_data = NULL; state->membership = NULL;
    fclose(fp);
    return -1;
}


// =========================================================================
// ====  VELOC + ReOMP combined mode  =====================================

// =========================================================================
#if defined(VELOC_AND_REOMP_CR)

#include <sys/time.h>
#include "veloc.h"
#include "reomp_record_cr.h"
#include "reomp_replay_cr.h"

static int g_inited = 0;
static int g_veloc_registered = 0;

#define VELOC_ID_CLUSTERS   0
#define VELOC_ID_MEMBERSHIP 1

static float *g_v_clusters   = NULL;
static int   *g_v_membership = NULL;

int cr_drv_init(int rank, const char *cfg_file) {
    if (g_inited) return 0;
    if (!cfg_file) {
        fprintf(stderr, "[VELOC+REOMP] ERROR: config file required\n");
        return -1;
    }

    if (VELOC_Init_single((unsigned int)rank, cfg_file) != VELOC_SUCCESS) {
        fprintf(stderr, "[VELOC+REOMP] ERROR: VELOC init failed\n");
        return -1;
    }

    reomp_record_cr_init(1, 0);
    reomp_replay_cr_init(1, 0);

    g_inited = 1;
    printf("[VELOC+REOMP] Initialized (rank=%d)\n", rank);
    return 0;
}

int cr_drv_protect(float *clusters_data, int *membership,
                    int nclusters, int nfeatures, int npoints) {
    if (!g_inited) return -1;

    /* Unprotect old buffers if already registered */
    if (g_veloc_registered) {
        VELOC_Mem_unprotect(VELOC_ID_CLUSTERS);
        VELOC_Mem_unprotect(VELOC_ID_MEMBERSHIP);
    }

    VELOC_Mem_protect(VELOC_ID_CLUSTERS, clusters_data,
                      (size_t)nclusters * (size_t)nfeatures,
                      sizeof(float));
    VELOC_Mem_protect(VELOC_ID_MEMBERSHIP, membership,
                      (size_t)npoints, sizeof(int));

    g_v_clusters   = clusters_data;
    g_v_membership = membership;
    g_veloc_registered = 1;

    return 0;
}


void cr_drv_finalize(void) {
    if (!g_inited) return;
    reomp_record_cr_finalize();
    reomp_replay_cr_finalize();
    VELOC_Finalize(1);
    g_inited = 0;
    g_veloc_registered = 0;
    g_v_clusters = NULL;
    g_v_membership = NULL;
    printf("[VELOC+REOMP] Finalized\n");
}

int cr_drv_checkpoint(int version, const char *reason, const cr_app_state_t *state) {
    if (!g_inited) return -1;
    if (!state) return -1;

    if (!g_veloc_registered ||
        g_v_clusters   != state->clusters_data ||
        g_v_membership != state->membership) {

        if (g_veloc_registered) {
            VELOC_Mem_unprotect(VELOC_ID_CLUSTERS);
            VELOC_Mem_unprotect(VELOC_ID_MEMBERSHIP);
        }

        VELOC_Mem_protect(VELOC_ID_CLUSTERS, state->clusters_data,
                          (size_t)state->nclusters * (size_t)state->nfeatures,
                          sizeof(float));
        VELOC_Mem_protect(VELOC_ID_MEMBERSHIP, state->membership,
                          (size_t)state->npoints, sizeof(int));

        g_v_clusters   = state->clusters_data;
        g_v_membership = state->membership;
        g_veloc_registered = 1;
    }

    printf("[VELOC+REOMP] Checkpoint: version=%d reason=%s loop=%d\n",
           version, reason ? reason : "", state->loop);

    struct timeval tv_start, tv_end;
    double elapsed;

    gettimeofday(&tv_start, NULL);
    if (cr_drv_app_save(state, version) != 0 ||
        VELOC_Checkpoint("kmeans", version) != VELOC_SUCCESS) {
        return -1;
    }
    gettimeofday(&tv_end, NULL);
    elapsed = (double)(tv_end.tv_sec - tv_start.tv_sec)
            + ((double)(tv_end.tv_usec - tv_start.tv_usec)) / 1000000.0;
    printf("WRITE CP TIME (VELOC): %lf (s)\n", elapsed);
    fflush(stdout);

    gettimeofday(&tv_start, NULL);
    if (reomp_replay_cr_request_checkpoint_version(version, "kmeans") != 0 ||
        reomp_record_cr_request_checkpoint_version(version, "kmeans") != 0) {
        return -1;
    }
    gettimeofday(&tv_end, NULL);
    elapsed = (double)(tv_end.tv_sec - tv_start.tv_sec)
            + ((double)(tv_end.tv_usec - tv_start.tv_usec)) / 1000000.0;
    printf("WRITE CP TIME (ReOMP): %lf (s)\n", elapsed);
    fflush(stdout);

    return 0;
}

int cr_drv_restart_test(void) {
    if (!g_inited) return -1;
    int version = VELOC_Restart_test("kmeans", 0);
    if (version >= 0) {
        printf("[VELOC+REOMP] Restart checkpoint available: version=%d\n", version);
    }
    return version;
}

int cr_drv_restore(int version, cr_app_state_t *state) {
    if (!g_inited) return -1;

    printf("[VELOC+REOMP] Restoring: version=%d\n", version);

    struct timeval tv_start, tv_end;
    double elapsed;

    /* If caller hasn't provided buffers (e.g. fresh restart), load companion
       file first to get sizes, allocate memory, then protect before VELOC recovery */
    if (state && (!state->clusters_data || !state->membership)) {
        cr_app_state_t loaded;
        if (cr_drv_app_load(version, &loaded) != 0) {
            fprintf(stderr, "[VELOC+REOMP] ERROR: no companion file, cannot determine buffer sizes\n");
            return -1;
        }

        state->nclusters = loaded.nclusters;
        state->nfeatures = loaded.nfeatures;
        state->npoints   = loaded.npoints;
        state->loop      = loaded.loop;
        state->delta     = loaded.delta;

        size_t cl_size = (size_t)state->nclusters * (size_t)state->nfeatures;
        state->clusters_data = (float *)malloc(cl_size * sizeof(float));
        state->membership    = (int *)malloc((size_t)state->npoints * sizeof(int));
        if (!state->clusters_data || !state->membership) {
            fprintf(stderr, "[VELOC+REOMP] ERROR: malloc failed for restore buffers\n");
            free(state->clusters_data); state->clusters_data = NULL;
            free(state->membership);    state->membership = NULL;
            free(loaded.clusters_data);
            free(loaded.membership);
            return -1;
        }

        /* Pre-fill from companion file so buffers have valid content before VELOC overwrites */
        memcpy(state->clusters_data, loaded.clusters_data, cl_size * sizeof(float));
        memcpy(state->membership, loaded.membership, (size_t)state->npoints * sizeof(int));
        free(loaded.clusters_data);
        free(loaded.membership);

        printf("[VELOC+REOMP] Allocated restore buffers: ncl=%d nfeat=%d npts=%d\n",
               state->nclusters, state->nfeatures, state->npoints);
    } else if (state && state->clusters_data && state->membership) {
        /* Buffers already provided by caller; load dimensions + loop/delta from companion file */
        cr_app_state_t loaded;
        if (cr_drv_app_load(version, &loaded) != 0) {
            return -1;
        }
        {
            state->nclusters = loaded.nclusters;
            state->nfeatures = loaded.nfeatures;
            state->npoints   = loaded.npoints;
            state->loop      = loaded.loop;
            state->delta     = loaded.delta;
            free(loaded.clusters_data);
            free(loaded.membership);
        }
    }

    /* Register memory buffers with VELOC so Recover_mem can restore them */
    if (state && state->clusters_data && state->membership) {
        VELOC_Mem_protect(VELOC_ID_CLUSTERS, state->clusters_data,
                          (size_t)state->nclusters * (size_t)state->nfeatures,
                          sizeof(float));
        VELOC_Mem_protect(VELOC_ID_MEMBERSHIP, state->membership,
                          (size_t)state->npoints, sizeof(int));
        g_v_clusters   = state->clusters_data;
        g_v_membership = state->membership;
        g_veloc_registered = 1;
    } else {
        fprintf(stderr, "[VELOC+REOMP] ERROR: no buffers to protect for VELOC recovery\n");
        return -1;
    }

    /* VELOC restores application state (clusters, membership in-place) */
    gettimeofday(&tv_start, NULL);
    int ret = VELOC_Restart_begin("kmeans", version);
    if (ret != VELOC_SUCCESS) {
        fprintf(stderr, "[VELOC+REOMP] ERROR: VELOC_Restart_begin failed\n");
        return -1;
    }
    ret = VELOC_Recover_mem();
    if (ret != VELOC_SUCCESS) {
        fprintf(stderr, "[VELOC+REOMP] ERROR: VELOC_Recover_mem failed\n");
        VELOC_Restart_end(0);
        return -1;
    }
    ret = VELOC_Restart_end(1);
    if (ret != VELOC_SUCCESS) {
        fprintf(stderr, "[VELOC+REOMP] ERROR: VELOC_Restart_end failed\n");
        return -1;
    }
    gettimeofday(&tv_end, NULL);
    elapsed = (double)(tv_end.tv_sec - tv_start.tv_sec)
            + ((double)(tv_end.tv_usec - tv_start.tv_usec)) / 1000000.0;
    printf("READ CP TIME (VELOC): %lf (s)\n", elapsed);
    fflush(stdout);

    /* ReOMP restores record/replay state */
    gettimeofday(&tv_start, NULL);
    if (reomp_replay_cr_restore_version(version) != 0 || reomp_record_cr_restore_version(version) != 0) {
        return -1;
    }
    gettimeofday(&tv_end, NULL);
    elapsed = (double)(tv_end.tv_sec - tv_start.tv_sec)
            + ((double)(tv_end.tv_usec - tv_start.tv_usec)) / 1000000.0;
    printf("READ CP TIME (ReOMP): %lf (s)\n", elapsed);
    fflush(stdout);

    if (state) {
        printf("[VELOC+REOMP] Restore complete: loop=%d delta=%.6f\n",
               state->loop, state->delta);
    }

    return 0;
}

int cr_drv_is_restore(void) {
    return (cr_drv_restart_test() >= 0) ? 1 : 0;
}


// =========================================================================
// ====  VELOC standalone mode  ===========================================
// =========================================================================
#elif defined(VELOC_CR)

#include "veloc.h"

static int g_veloc_inited = 0;

int cr_drv_init(int rank, const char *cfg_file) {
    if (g_veloc_inited) return 0;
    if (!cfg_file) {
        fprintf(stderr, "[VELOC] ERROR: config file required\n");
        return -1;
    }
    if (VELOC_Init_single((unsigned int)rank, cfg_file) != VELOC_SUCCESS) {
        fprintf(stderr, "[VELOC] ERROR: init failed\n");
        return -1;
    }
    g_veloc_inited = 1;
    printf("[VELOC] Initialized (rank=%d)\n", rank);
    return 0;
}

void cr_drv_finalize(void) {
    if (!g_veloc_inited) return;
    VELOC_Finalize(1);
    g_veloc_inited = 0;
    printf("[VELOC] Finalized\n");
}

int cr_drv_checkpoint(int version, const char *reason, const cr_app_state_t *state) {
    if (!g_veloc_inited) return -1;
    if (!state) return -1;
    printf("[VELOC] Checkpoint: version=%d reason=%s\n", version, reason ? reason : "");

    VELOC_Mem_protect(0, state->clusters_data,
                      (size_t)state->nclusters * (size_t)state->nfeatures,
                      sizeof(float));
    VELOC_Mem_protect(1, state->membership, (size_t)state->npoints, sizeof(int));

    VELOC_Checkpoint("kmeans", version);
    return 0;
}

int cr_drv_restart_test(void) {
    if (!g_veloc_inited) return -1;
    return VELOC_Restart_test("kmeans", 0);
}

int cr_drv_restore(int version, cr_app_state_t *state) {
    if (!g_veloc_inited) return -1;
    printf("[VELOC] Restoring: version=%d\n", version);

    int ret = VELOC_Restart("kmeans", version);
    if (ret != VELOC_SUCCESS) {
        fprintf(stderr, "[VELOC] ERROR: restart failed\n");
        return -1;
    }

    if (state) {
        int rv = cr_drv_app_load(version, state);
        if (rv == 0) {
            printf("[VELOC] Restore complete: loop=%d delta=%.6f\n",
                   state->loop, state->delta);
        }
        return rv;
    }
    return 0;
}

int cr_drv_is_restore(void) {
    return (cr_drv_restart_test() >= 0) ? 1 : 0;
}


// =========================================================================
// ====  ReOMP standalone mode  ===========================================
// =========================================================================
#elif defined(REOMP_CR)

#include "reomp_record_cr.h"
#include "reomp_replay_cr.h"

static int g_reomp_inited = 0;

int cr_drv_init(int rank, const char *cfg_file) {
    (void)cfg_file;
    if (g_reomp_inited) return 0;
    reomp_record_cr_init(1, 0);
    reomp_record_cr_on_mpi_init(rank);
    reomp_replay_cr_init(1, 0);
    reomp_replay_cr_on_mpi_init(rank);
    g_reomp_inited = 1;
    printf("[REOMP] Initialized (rank=%d)\n", rank);
    return 0;
}

void cr_drv_finalize(void) {
    if (!g_reomp_inited) return;
    reomp_record_cr_finalize();
    reomp_replay_cr_finalize();
    g_reomp_inited = 0;
    printf("[REOMP] Finalized\n");
}

int cr_drv_checkpoint(int version, const char *reason, const cr_app_state_t *state) {
    if (!g_reomp_inited) return -1;
    if (state) cr_drv_app_save(state, version);
    printf("[REOMP] Checkpoint: version=%d reason=%s\n", version, reason ? reason : "");
    reomp_record_cr_request_checkpoint_version(version, reason);
    reomp_replay_cr_request_checkpoint(reason);
    return 0;
}

int cr_drv_restart_test(void) {
    if (reomp_record_cr_is_restore()) return 1;
    return 0;
}

int cr_drv_restore(int version, cr_app_state_t *state) {
    printf("[REOMP] Restoring: version=%d\n", version);
    int ret_rec = reomp_record_cr_restore_version(version);
    if (ret_rec == 0) {
        printf("[REOMP] Restored via record mode\n");
        return state ? cr_drv_app_load(version, state) : 0;
    }
    int ret_rep = (version > 0) ? reomp_replay_cr_restore_version(version)
                                : reomp_replay_cr_restore();
    if (ret_rep != 0) {
        fprintf(stderr, "[REOMP] ERROR: restore failed\n");
        return -1;
    }
    printf("[REOMP] Restored via replay mode\n");
    return state ? cr_drv_app_load(version, state) : 0;
}

int cr_drv_is_restore(void) {
    return reomp_record_cr_is_restore();
}


// =========================================================================
// ====  NO CR mode (stubs)  ==============================================
// =========================================================================
#else

int cr_drv_init(int rank, const char *cfg_file) {
    (void)rank; (void)cfg_file;
    printf("[CR] No CR mode enabled.\n");
    return 0;
}
void cr_drv_finalize(void) {}
int cr_drv_checkpoint(int version, const char *reason, const cr_app_state_t *state) {
    (void)version; (void)reason; (void)state; return 0;
}
int cr_drv_restart_test(void) { return -1; }
int cr_drv_restore(int version, cr_app_state_t *state) {
    (void)version; (void)state; return -1;
}
int cr_drv_is_restore(void) { return 0; }
int cr_drv_protect(float *clusters_data, int *membership,
                    int nclusters, int nfeatures, int npoints) {
    (void)clusters_data; (void)membership;
    (void)nclusters; (void)nfeatures; (void)npoints;
    return 0;
}


#endif
