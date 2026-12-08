# HOKUSAI checkpoint/restart benchmarks

The MPI versions of CoMD, heatdis, HPCCG, miniFE and miniVite are under
[rempi](rempi/). The OpenMP versions of HPCCG, kmeans and HACC are under
[reomp](reomp/). HPCCG has separate adaptations for the two runtimes.

The build and run commands below use the scripts and inputs in the HOKUSAI
working copy. ReMPI applications that perform MPI setup before recovery
also require the tracing controls described in rempi/startup.h.

## Build

From this directory, run:

```bash
./build.sh
```

The script uses the project installations in `../../veloc_install` and
`../../rempi_with_cr_install`. Set `VELOC_PREFIX`, `REMPI_PREFIX`,
`I_MPI_ROOT`, or `REOMP_LLVM_PREFIX` to select a different installation.
Use the LLVM installation that built the installed ReOMP plugin. The kmeans
test uses `reomp/kmeans/204800.txt`, which is copied from the HOKUSAI
experimental directory and kept out of Git. Set `KMEANS_INPUT` to use
another absolute path to that input.

## Run

Submit the suites from this directory. Each job launches the benchmark ranks
with `srun --mpi=pmi2` and uses its own VELOC storage and logs.

```bash
mkdir -p .runs
sbatch --partition=mpc --account=RB230078 --nodes=2 --ntasks-per-node=1 \
  --cpus-per-task=1 --time=00:10:00 --output='.runs/slurm-%j.out' \
  ./run.sh rempi CoMD heatdis HPCCG miniFE miniVite
sbatch --partition=mpc --account=RB230078 --nodes=1 --ntasks-per-node=1 \
  --cpus-per-task=2 --time=00:10:00 --output='.runs/slurm-%j.out' \
  ./run.sh reomp HPCCG kmeans HACC
```

The ReMPI suite uses two MPI ranks on two nodes and BASIC encoding without
gzip. The ReOMP suite uses one MPI rank and two OpenMP threads. The HACC
build enables its existing synthetic race hook to exercise ReOMP logging.
The tests use synchronous VELOC storage and small workloads for functional
verification.

Each benchmark produces an uninterrupted reference recording. The test
injects a failure after a successful checkpoint in record mode and in
replay mode, then relaunches the application from each checkpoint. It
compares application results with the reference, checks ReMPI's validation
hash and verifies that replay leaves the original log files unchanged.

Results are in `.runs/<job-id>/status.tsv` and the phase logs in that
job's benchmark directories.
