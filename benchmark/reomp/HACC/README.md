# HACC with VELOC and ReOMP checkpoint/restart

This directory contains the HACC particle-force benchmark with application-level checkpoints managed by VELOC and ReOMP record/replay state checkpoints. The original benchmark is preserved in ../HACC.

The worksharing loop is split into batches. At each batch boundary, all OpenMP loop iterations in that batch have completed. VELOC checkpoints the application progress and saved results; ReOMP checkpoints the record/replay runtime state with the same version number. On restart, the VELOC version is restored first and that exact version is then passed to both ReOMP restore functions. Each HACC outer iteration regenerates its inputs from the iteration number, so the application resumes at the next iteration without storing temporary particle arrays.

The benchmark runs the 4th-, 5th-, and 6th-order kernels, each for num_iters iterations. The progress printed with each checkpoint uses the combined count across all three kernels.

## Build

On HOKUSAI, use the same Clang, VELOC, and ReOMP installations as for the existing HPCCG/kmeans integration. Paths can be overridden:

    make VELOC_HOME=/path/to/veloc REOMP_HOME=/path/to/reomp \
         REOMP_PLUGIN=/path/to/reomp/lib/libreompir.so

The default paths match the current benchmark scripts. CMake is also supported:

    cmake -S . -B build \
      -DVELOC_HOME=/path/to/veloc \
      -DREOMP_HOME=/path/to/reomp \
      -DREOMP_PLUGIN=/path/to/reomp/lib/libreompir.so
    cmake --build build

## Run and restart

The run.sh script uses positional arguments in the same order as the HPCCG and kmeans scripts:

    bash run.sh THREADS NUM_ITERS CP_INTERVAL PHASE RUN_ID

The defaults are 4 threads, 2,000 iterations per kernel, a checkpoint every 100 iterations, the record-write phase, and run ID hacc. The available phases are:

    record-write
    record-restore
    replay-prepare
    replay-write
    replay-restore

For example, start a record-mode run with:

    bash run.sh 64 2000 100 record-write experiment1

After an interruption, resume with the same parameters and run ID:

    bash run.sh 64 2000 100 record-restore experiment1

For replay mode, first create a complete record stream, then run replay:

    bash run.sh 64 2000 100 replay-prepare experiment1
    bash run.sh 64 2000 100 replay-write experiment1
    bash run.sh 64 2000 100 replay-restore experiment1

The script builds HACCKernels if it is missing and does not delete previous data. Use a new run ID for each fresh experiment; keep the same ID and retain the generated state_hacc, record_hacc, and reomp_ckpt_hacc directories when restarting.

## ReOMP environment

As in the existing kmeans integration, set the standard ReOMP variables for the desired mode and reuse the same checkpoint directory and run ID when restarting.

For record mode, enable REOMP_RECORD_CKPT_ENABLE=1 and set REOMP_RECORD_CKPT_DIR, REOMP_RECORD_CKPT_RUN_ID, and REOMP_RECORD_RESTORE_FROM=latest.

For replay mode, enable REOMP_REPLAY_CKPT_ENABLE=1 and set REOMP_REPLAY_CKPT_DIR, REOMP_REPLAY_CKPT_RUN_ID, and REOMP_REPLAY_RESTORE_FROM=latest.

Set REOMP_MODE=0 for record and REOMP_MODE=1 for replay. The corresponding record/replay data directory is selected with REOMP_DIR. Do not reuse checkpoint storage from another benchmark; the VELOC dataset name is HACC.

The HACC source license and required acknowledgements are retained in COPYING and the source headers. The checkpoint/restart modifications are identified in main.cpp. For a fresh experiment, choose a new run ID. After an interruption, keep the generated state and use the matching restore phase.
