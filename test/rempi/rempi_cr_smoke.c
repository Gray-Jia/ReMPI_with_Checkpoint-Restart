/* Standalone MPI/VELOC regression for BASIC record and replay restart. */
#include <inttypes.h>
#include <mpi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <veloc.h>

struct progress {
    int step;
    uint64_t sum;
};

static void require(int condition, const char *message)
{
    if (condition) return;
    fprintf(stderr, "%s\n", message);
    MPI_Abort(MPI_COMM_WORLD, 1);
}

int main(int argc, char **argv)
{
    int rank, ranks, provided;
    MPI_Init_thread(&argc, &argv, MPI_THREAD_MULTIPLE, &provided);
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &ranks);
    require(ranks == 2 && argc == 3, "Usage: rempi_cr_smoke VELOC.cfg plain|crash|restore|split-crash|split-restore");

    const int split = strncmp(argv[2], "split-", 6) == 0;
    const char *action = argv[2] + (split ? 6 : 0);
    const int crash = strcmp(action, "crash") == 0;
    const int restore = strcmp(action, "restore") == 0;
    require(crash || restore || strcmp(argv[2], "plain") == 0, "Invalid smoke test mode");
    struct progress state = {0, 0};
    require(VELOC_Init(MPI_COMM_WORLD, argv[1]) == VELOC_SUCCESS, "Cannot initialize VELOC");
    require(VELOC_Mem_protect(0, &state, 1, sizeof(state)) == VELOC_SUCCESS, "Cannot protect progress");
    if (restore) {
        const int version = VELOC_Restart_test("rempi_smoke", 0);
        require(version == 2, "Unexpected restart version");
        if (split) {
            require(VELOC_Restart_begin("rempi_smoke", version) == VELOC_SUCCESS, "Restart begin failed");
            const int recovered = VELOC_Recover_mem() == VELOC_SUCCESS;
            require(VELOC_Restart_end(recovered) == VELOC_SUCCESS, "Restart end failed");
        } else {
            require(VELOC_Restart("rempi_smoke", version) == VELOC_SUCCESS, "Restore failed");
        }
        require(state.step == 2, "Unexpected restored application step");
    }

    for (; state.step < 10;) {
        if (state.step < 4) {
            /* The recording merges these probes across iterations. At the replay
               checkpoint no MPI request is active, but part of the run remains. */
            for (int n = 0; n < 11; ++n) {
                int flag = 0;
                MPI_Iprobe(MPI_ANY_SOURCE, 91, MPI_COMM_WORLD, &flag, MPI_STATUS_IGNORE);
                require(!flag, "Unexpected probe message");
                ++state.sum;
            }
        } else {
            for (int n = 0; n < 192; ++n) {
                int sent = 11 * state.step + rank + n, received = -1;
                MPI_Request requests[2];
                MPI_Irecv(&received, 1, MPI_INT, MPI_ANY_SOURCE, 92, MPI_COMM_WORLD, &requests[0]);
                MPI_Isend(&sent, 1, MPI_INT, 1 - rank, 92, MPI_COMM_WORLD, &requests[1]);
                MPI_Waitall(2, requests, MPI_STATUSES_IGNORE);
                state.sum += received;
            }
        }
        ++state.step;
        if (crash && (state.step == 2 || (split && state.step == 3))) {
            if (split) {
                require(VELOC_Checkpoint_begin("rempi_smoke", state.step) == VELOC_SUCCESS, "Checkpoint begin failed");
                const int saved = VELOC_Checkpoint_mem() == VELOC_SUCCESS;
                require(VELOC_Checkpoint_end(saved) == VELOC_SUCCESS, "Checkpoint end failed");
            } else {
                require(VELOC_Checkpoint("rempi_smoke", state.step) == VELOC_SUCCESS, "Checkpoint failed");
            }
        }
        if (crash && state.step == 8) {
            /* Give the recording worker time to publish a post-checkpoint tail. */
            usleep(200000);
            MPI_Barrier(MPI_COMM_WORLD);
            if (rank == 0) MPI_Abort(MPI_COMM_WORLD, 42);
            MPI_Barrier(MPI_COMM_WORLD);
        }
    }
    printf("RESULT rank=%d step=%d sum=%" PRIu64 "\n", rank, state.step, state.sum);
    require(VELOC_Finalize(1) == VELOC_SUCCESS, "Cannot finalize VELOC");
    MPI_Finalize();
    return 0;
}
