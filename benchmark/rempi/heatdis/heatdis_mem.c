#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>

#include "heatdis.h"
#include "include/veloc.h"

/*
    This sample application is based on the heat distribution code
    originally developed within the FTI project: github.com/leobago/fti
*/

static const unsigned int CKPT_FREQ = ITER_TIMES / 3;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} log_buffer_t;

static void log_init(log_buffer_t *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void log_reserve(log_buffer_t *b, size_t add) {
    size_t need = b->len + add + 1;
    if (need > b->cap) {
        size_t newcap = b->cap ? b->cap : 1024;
        while (newcap < need) newcap *= 2;
        char *nd = (char *)realloc(b->data, newcap);
        if (nd) { b->data = nd; b->cap = newcap; }
    }
}

static void log_appendf(log_buffer_t *b, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) { va_end(ap); return; }
    log_reserve(b, (size_t)n);
    vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

static void log_free(log_buffer_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

void initData(int nbLines, int M, int rank, double *h) {
    int i, j;
    for (i = 0; i < nbLines; i++) {
        for (j = 0; j < M; j++) {
            h[(i*M)+j] = 0;
        }
    }
    if (rank == 0) {
        for (j = (M*0.1); j < (M*0.9); j++) {
            h[j] = 100;
        }
    }
}

double doWork(int numprocs, int rank, int M, int nbLines, double *g, double *h) {
    int i,j;
    MPI_Request req1[2], req2[2];
    MPI_Status status1[2], status2[2];
    double localerror;
    localerror = 0;
    for(i = 0; i < nbLines; i++) {
        for(j = 0; j < M; j++) {
            h[(i*M)+j] = g[(i*M)+j];
        }
    }
    if (rank > 0) {
        MPI_Isend(g+M, M, MPI_DOUBLE, rank-1, WORKTAG, MPI_COMM_WORLD, &req1[0]);
        MPI_Irecv(h,   M, MPI_DOUBLE, rank-1, WORKTAG, MPI_COMM_WORLD, &req1[1]);
    }
    if (rank < numprocs - 1) {
        MPI_Isend(g+((nbLines-2)*M), M, MPI_DOUBLE, rank+1, WORKTAG, MPI_COMM_WORLD, &req2[0]);
        MPI_Irecv(h+((nbLines-1)*M), M, MPI_DOUBLE, rank+1, WORKTAG, MPI_COMM_WORLD, &req2[1]);
    }
    if (rank > 0) {
        MPI_Waitall(2,req1,status1);
    }
    if (rank < numprocs - 1) {
        MPI_Waitall(2,req2,status2);
    }
    for(i = 1; i < (nbLines-1); i++) {
        for(j = 0; j < M; j++) {
            g[(i*M)+j] = 0.25*(h[((i-1)*M)+j]+h[((i+1)*M)+j]+h[(i*M)+j-1]+h[(i*M)+j+1]);
            if(localerror < fabs(g[(i*M)+j] - h[(i*M)+j])) {
                localerror = fabs(g[(i*M)+j] - h[(i*M)+j]);
            }
        }
    }
    if (rank == (numprocs-1)) {
        for(j = 0; j < M; j++) {
            g[((nbLines-1)*M)+j] = g[((nbLines-2)*M)+j];
        }
    }
    return localerror;
}

int main(int argc, char *argv[]) {
    int rank, nbProcs, nbLines, i, M, arg;
    double wtime, *h, *g, memSize, localerror, globalerror = 1;
    double restart_time_local = 0.0;
    int restart_participated_local = 0;
    double checkpoint_time_local = 0.0;
    double checkpoint_time_sum_local = 0.0;
    int checkpoint_events_local = 0;
    double finalize_time_local = 0.0;
    double iter_time_local = 0.0, iter_time_max = 0.0;
    log_buffer_t logbuf;
    log_init(&logbuf);

    if (argc < 3) {
	printf("Usage: %s <mem_in_mb> <cfg_file>\n", argv[0]);
	exit(1);
    }

    MPI_Init(&argc, &argv);
    MPI_Comm_size(MPI_COMM_WORLD, &nbProcs);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);

    if (sscanf(argv[1], "%d", &arg) != 1) {
        printf("Wrong memory size! See usage\n");
	exit(3);
    }
    if (VELOC_Init(MPI_COMM_WORLD, argv[2]) != VELOC_SUCCESS) {
	printf("Error initializing VELOC! Aborting...\n");
	exit(2);
    }

    M = (int)sqrt((double)(arg * 1024.0 * 1024.0 * nbProcs) / (2 * sizeof(double))); // two matrices needed
    nbLines = (M / nbProcs) + 3;
    h = (double *) malloc(sizeof(double *) * M * nbLines);
    g = (double *) malloc(sizeof(double *) * M * nbLines);
    initData(nbLines, M, rank, g);
    memSize = M * nbLines * 2 * sizeof(double) / (1024 * 1024);

    if (rank == 0) {
	printf("Local data size is %d x %d = %f MB (%d).\n", M, nbLines, memSize, arg);
        log_appendf(&logbuf, "Local data size is %d x %d = %f MB (%d).\n", M, nbLines, memSize, arg);
    }
    if (rank == 0) {
	printf("Target precision : %f \n", PRECISION);
        log_appendf(&logbuf, "Target precision : %f \n", PRECISION);
    }
    if (rank == 0) {
	printf("Maximum number of iterations : %d \n", ITER_TIMES);
        log_appendf(&logbuf, "Maximum number of iterations : %d \n", ITER_TIMES);
    }

    VELOC_Mem_protect(0, &i, 1, sizeof(int));
    VELOC_Mem_protect(1, h, M * nbLines, sizeof(double));
    VELOC_Mem_protect(2, g, M * nbLines, sizeof(double));

    wtime = MPI_Wtime();
    int v = VELOC_Restart_test("heatdis", 0);
    if (v > 0) {
        printf("Previous checkpoint found at iteration %d, initiating restart...\n", v);
        if (rank == 0)
            log_appendf(&logbuf, "Previous checkpoint found at iteration %d, initiating restart...\n", v);
	// v can be any version, independent of what VELOC_Restart_test is returning
        {
            double t0 = MPI_Wtime();
            int rc = VELOC_Restart("heatdis", v);
            double t1 = MPI_Wtime();
            restart_time_local = t1 - t0;
            restart_participated_local = 1;
            if (rc != VELOC_SUCCESS) {
            printf("Error restarting from checkpoint! Aborting...\n");
            exit(2);
            }
        }
    } else
	i = 0;
    double iter_start = MPI_Wtime();
    while(i < ITER_TIMES) {
        localerror = doWork(nbProcs, rank, M, nbLines, g, h);
        if (((i % ITER_OUT) == 0) && (rank == 0)) {
	    printf("Step : %d, error = %f\n", i, globalerror);
            log_appendf(&logbuf, "Step : %d, error = %f\n", i, globalerror);
        }
        if ((i % REDUCE) == 0)
	    MPI_Allreduce(&localerror, &globalerror, 1, MPI_DOUBLE, MPI_MAX, MPI_COMM_WORLD);
        if (globalerror < PRECISION)
	    break;
	i++;
        if (i % CKPT_FREQ == 0) {
            double t0 = MPI_Wtime();
            int rc = VELOC_Checkpoint("heatdis", i);
            double t1 = MPI_Wtime();
            checkpoint_time_local = t1 - t0;
            checkpoint_time_sum_local += checkpoint_time_local;
            checkpoint_events_local++;
            if (rc != VELOC_SUCCESS) {
                printf("Error checkpointing! Aborting...\n");
                exit(2);
            }
        }
    }
    iter_time_local = MPI_Wtime() - iter_start;
    MPI_Reduce(&iter_time_local, &iter_time_max, 1, MPI_DOUBLE, MPI_MAX, 0, MPI_COMM_WORLD);
    if (rank == 0) {
        printf("BENCHMARK_RESULT steps=%d error=%.17g\n", i, globalerror);
	printf("Execution finished in %lf seconds.\n", MPI_Wtime() - wtime);
        log_appendf(&logbuf, "Execution finished in %lf seconds.\n", MPI_Wtime() - wtime);
    }

    free(h);
    free(g);
    {
        double t0 = MPI_Wtime();
        VELOC_Finalize(1);
        double t1 = MPI_Wtime();
        finalize_time_local = t1 - t0;
    }
    // Aggregate and report averages before MPI_Finalize
    {
        // Restart (read) average across participating ranks
        double restart_time_sum = 0.0;
        int restart_count_sum = 0;
        MPI_Reduce(&restart_time_local, &restart_time_sum, 1, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);
        MPI_Reduce(&restart_participated_local, &restart_count_sum, 1, MPI_INT, MPI_SUM, 0, MPI_COMM_WORLD);
        double avg_restart_time = 0.0;
        int has_restart = (restart_count_sum > 0);
        if (has_restart)
            avg_restart_time = restart_time_sum / restart_count_sum;
        if (rank == 0) {
            if (has_restart) {
                printf("Average checkpoint read time: %lf seconds.\n", avg_restart_time);
                log_appendf(&logbuf, "Average checkpoint read time: %lf seconds.\n", avg_restart_time);
            } else {
                printf("Average checkpoint read time: N/A (no restart).\n");
                log_appendf(&logbuf, "Average checkpoint read time: N/A (no restart).\n");
            }
        }

        // Checkpoint write call average across all ranks and events
        double checkpoint_time_sum_total = 0.0;
        int checkpoint_events_total = 0;
        MPI_Reduce(&checkpoint_time_sum_local, &checkpoint_time_sum_total, 1, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);
        MPI_Reduce(&checkpoint_events_local, &checkpoint_events_total, 1, MPI_INT, MPI_SUM, 0, MPI_COMM_WORLD);
        double avg_ckpt_call = 0.0;
        int has_ckpt = (checkpoint_events_total > 0);
        if (has_ckpt)
            avg_ckpt_call = checkpoint_time_sum_total / checkpoint_events_total;
        if (rank == 0) {
            if (has_ckpt) {
                printf("Average checkpoint write call time: %lf seconds.\n", avg_ckpt_call);
                log_appendf(&logbuf, "Average checkpoint write call time: %lf seconds.\n", avg_ckpt_call);
            } else {
                printf("Average checkpoint write call time: N/A (no checkpoints).\n");
                log_appendf(&logbuf, "Average checkpoint write call time: N/A (no checkpoints).\n");
            }
        }

        // Finalize wait average (represents async write completion wait)
        double finalize_time_sum = 0.0;
        MPI_Reduce(&finalize_time_local, &finalize_time_sum, 1, MPI_DOUBLE, MPI_SUM, 0, MPI_COMM_WORLD);
        double avg_finalize = finalize_time_sum / nbProcs;
        if (rank == 0) {
            printf("Average finalize wait time: %lf seconds.\n", avg_finalize);
            log_appendf(&logbuf, "Average finalize wait time: %lf seconds.\n", avg_finalize);
        }

        // Iteration total time (max across ranks)
        if (rank == 0) {
            printf("Iteration total time (max across ranks): %lf seconds.\n", iter_time_max);
            log_appendf(&logbuf, "Iteration total time (max across ranks): %lf seconds.\n", iter_time_max);
        }

        // Write YAML file named by current execution time (rank 0)
        if (rank == 0) {
            time_t now = time(NULL);
            struct tm lt;
            #ifdef _WIN32
            localtime_s(&lt, &now);
            #else
            lt = *localtime(&now);
            #endif
            char ts[32];
            strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &lt);
            char fname[64];
            snprintf(fname, sizeof(fname), "%s.yaml", ts);
            FILE *yf = fopen(fname, "w");
            if (yf) {
                fprintf(yf, "timestamp: \"%s\"\n", ts);
                fprintf(yf, "program:\n");
                fprintf(yf, "  name: \"%s\"\n", argv[0]);
                fprintf(yf, "  args:\n");
                fprintf(yf, "    mem_mb: %d\n", arg);
                fprintf(yf, "    cfg_file: \"%s\"\n", argv[2]);
                fprintf(yf, "mpi:\n");
                fprintf(yf, "  ranks: %d\n", nbProcs);
                fprintf(yf, "metrics:\n");
                if (has_restart)
                    fprintf(yf, "  checkpoint_read_avg_sec: %lf\n", avg_restart_time);
                else
                    fprintf(yf, "  checkpoint_read_avg_sec: null\n");
                if (has_ckpt)
                    fprintf(yf, "  checkpoint_write_call_avg_sec: %lf\n", avg_ckpt_call);
                else
                    fprintf(yf, "  checkpoint_write_call_avg_sec: null\n");
                fprintf(yf, "  finalize_wait_avg_sec: %lf\n", avg_finalize);
                fprintf(yf, "  iteration_total_max_rank_sec: %lf\n", iter_time_max);
                fprintf(yf, "logs: |\n");
                if (logbuf.data && logbuf.len > 0) {
                    // indent each line by two spaces
                    size_t pos = 0;
                    while (pos < logbuf.len) {
                        size_t start = pos;
                        while (pos < logbuf.len && logbuf.data[pos] != '\n') pos++;
                        size_t end = pos;
                        fprintf(yf, "  %.*s\n", (int)(end - start), logbuf.data + start);
                        if (pos < logbuf.len && logbuf.data[pos] == '\n') pos++;
                    }
                }
                fclose(yf);
                printf("Saved YAML log: %s\n", fname);
            } else {
                printf("Failed to create YAML log file.\n");
            }
        }
    }
    MPI_Finalize();
    log_free(&logbuf);
    return 0;
}
