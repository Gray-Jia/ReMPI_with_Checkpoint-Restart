/*
 *                 Copyright (C) 2017, UChicago Argonne, LLC
 *                            All Rights Reserved
 *
 *           Hardware/Hybrid Cosmology Code (HACC), Version 1.0
 *
 * Salman Habib, Adrian Pope, Hal Finkel, Nicholas Frontiere, Katrin Heitmann,
 *      Vitali Morozov, Jeffrey Emberson, Thomas Uram, Esteban Rangel
 *                        (Argonne National Laboratory)
 *
 *  David Daniel, Patricia Fasel, Chung-Hsing Hsu, Zarija Lukic, James Ahrens
 *                      (Los Alamos National Laboratory)
 *
 *                               George Zagaris
 *                                 (Kitware)
 *
 *                            OPEN SOURCE LICENSE
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *   1. Redistributions of source code must retain the above copyright notice,
 *      this list of conditions and the following disclaimer. Software changes,
 *      modifications, or derivative works, should be noted with comments and
 *      the author and organization’s name.
 *
 *   2. Redistributions in binary form must reproduce the above copyright
 *      notice, this list of conditions and the following disclaimer in the
 *      documentation and/or other materials provided with the distribution.
 *
 *   3. Neither the names of UChicago Argonne, LLC or the Department of Energy
 *      nor the names of its contributors may be used to endorse or promote
 *      products derived from this software without specific prior written
 *      permission.
 *
 *   4. The software and the end-user documentation included with the
 *      redistribution, if any, must include the following acknowledgment:
 *
 *     "This product includes software produced by UChicago Argonne, LLC under
 *      Contract No. DE-AC02-06CH11357 with the Department of Energy."
 *
 * *****************************************************************************
 *                                DISCLAIMER
 * THE SOFTWARE IS SUPPLIED "AS IS" WITHOUT WARRANTY OF ANY KIND. NEITHER THE
 * UNITED STATES GOVERNMENT, NOR THE UNITED STATES DEPARTMENT OF ENERGY, NOR 
 * UCHICAGO ARGONNE, LLC, NOR ANY OF THEIR EMPLOYEES, MAKES ANY WARRANTY, 
 * EXPRESS OR IMPLIED, OR ASSUMES ANY LEGAL LIABILITY OR RESPONSIBILITY FOR THE
 * ACCURARY, COMPLETENESS, OR USEFULNESS OF ANY INFORMATION, DATA, APPARATUS,
 * PRODUCT, OR PROCESS DISCLOSED, OR REPRESENTS THAT ITS USE WOULD NOT INFRINGE
 * PRIVATELY OWNED RIGHTS.
 *
 * *****************************************************************************
 */

#include "HACCKernels.h"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <string>
#include <sys/time.h>
#include <vector>

#include "veloc.h"
#include "reomp_record_cr.h"
#include "reomp_replay_cr.h"

#ifdef _OPENMP
#include <omp.h>
#endif

// Checkpoint/restart integration for HACC using VELOC for application state
// and ReOMP for the OpenMP record/replay runtime state.
//
// The outer iterations are independent and seeded by iteration number. The
// loop is split into batches so checkpoints are requested after each OpenMP
// worksharing region has completed.

namespace {

const int kKernelCount = 3;
const char *kVelocDataset = "HACC";

struct HACCAppState {
  int num_iters;
  int checkpoint_interval;
  int kernel_index;
  int next_iteration;
  int checkpoint_version;
  float result[kKernelCount][3];
  double elapsed_seconds[kKernelCount];
};

HACCAppState g_app = {};
bool g_veloc_initialized = false;
bool g_reomp_initialized = false;
bool g_restore_requested = false;

#ifdef HACC_TEST_RACE
// Test-only hook used to verify that Archer reports are consumed by the
// ReOMP instrumentation pass. This value is intentionally racy and must not
// be enabled for benchmark measurements.
volatile int g_reomp_test_counter = 0;

void run_reomp_race_test() {
#ifdef _OPENMP
#pragma omp parallel num_threads(2) shared(g_reomp_test_counter)
#endif
  {
    for (int i = 0; i < 100000; ++i) {
      g_reomp_test_counter = g_reomp_test_counter + 1;
    }
  }
}
#endif

double seconds_between(const timeval &start, const timeval &end) {
  return static_cast<double>(end.tv_sec - start.tv_sec) +
         static_cast<double>(end.tv_usec - start.tv_usec) / 1000000.0;
}

void print_checkpoint_timing(const char *operation, double veloc_seconds,
                             double reomp_seconds) {
  const std::ios::fmtflags old_flags = std::cout.flags();
  const std::streamsize old_precision = std::cout.precision();
  std::cout << "\033[32m" << std::fixed << std::setprecision(6)
            << operation << " CP TIME: VELOC=" << veloc_seconds
            << " ReOMP-C/R=" << reomp_seconds << " (s)\033[0m\n";
  std::cout.flags(old_flags);
  std::cout.precision(old_precision);
}

const int IListMin = 250;
const int IListMax = 2250;
const int PMin = 75;
const int PMax = 150;
const float SofteningLen = 0.1f;
const float MaxSep = 3.2f;
const float OffsetAdjFrac = 0.1f;

unsigned int rand32(unsigned int &state) {
  unsigned int x = state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  return (state = x);
}

float randflt(unsigned int &state) {
  return static_cast<float>(rand32(state)) /
         static_cast<float>(0xffffffffu);
}

void usage(const char *program) {
  std::cerr << "Usage: " << program
            << " <veloc_cfg> [num_iters=2000] [checkpoint_interval=100]"
               " [--restore]\n"
            << "  checkpoint_interval=0 disables checkpoint creation\n";
}

bool initialize_cr(const char *config_path) {
  if (VELOC_Init_single(0, config_path) != VELOC_SUCCESS) {
    std::cerr << "[HACC] VELOC initialization failed\n";
    return false;
  }
  g_veloc_initialized = true;

  reomp_record_cr_init(1, 0);
  reomp_replay_cr_init(1, 0);
  g_reomp_initialized = true;

  VELOC_Mem_protect(0, &g_app, 1, sizeof(g_app));
  return true;
}

void finalize_cr() {
  if (g_reomp_initialized) {
    reomp_record_cr_finalize();
    reomp_replay_cr_finalize();
    g_reomp_initialized = false;
  }
  if (g_veloc_initialized) {
    const int status = VELOC_Finalize(1);
    if (status != VELOC_SUCCESS) {
      std::cerr << "[HACC] Warning: VELOC_Finalize returned "
                << status << '\n';
    }
    g_veloc_initialized = false;
  }
}

bool restore_checkpoint() {
  const int version = VELOC_Restart_test(kVelocDataset, 0);
  if (version < 0) {
    std::cerr << "[HACC] No VELOC checkpoint is available to restore\n";
    return false;
  }

  timeval t_read_start, t_read_mid, t_read_end;
  gettimeofday(&t_read_start, nullptr);
  if (VELOC_Restart_begin(kVelocDataset, version) != VELOC_SUCCESS) {
    std::cerr << "[HACC] VELOC_Restart_begin failed for version "
              << version << '\n';
    return false;
  }
  int status = VELOC_Recover_mem();
  if (status != VELOC_SUCCESS) {
    std::cerr << "[HACC] VELOC_Recover_mem failed for version "
              << version << '\n';
    VELOC_Restart_end(0);
    return false;
  }
  if (VELOC_Restart_end(1) != VELOC_SUCCESS) {
    std::cerr << "[HACC] VELOC_Restart_end failed for version "
              << version << '\n';
    return false;
  }

  // App and ReOMP state must be restored from the same checkpoint version.
  if (g_app.checkpoint_version != version) {
    std::cerr << "[HACC] Checkpoint version mismatch: VELOC selected "
              << version << " but application state contains "
              << g_app.checkpoint_version << '\n';
    return false;
  }
  gettimeofday(&t_read_mid, nullptr);
  if (reomp_replay_cr_restore_version(version) != 0 ||
      reomp_record_cr_restore_version(version) != 0) {
    std::cerr << "[HACC] ReOMP restore failed for version "
              << version << '\n';
    return false;
  }
  gettimeofday(&t_read_end, nullptr);
  print_checkpoint_timing(
      "READ", seconds_between(t_read_start, t_read_mid),
      seconds_between(t_read_mid, t_read_end));

  const int total_iterations = kKernelCount * g_app.num_iters;
  const int completed =
      g_app.kernel_index * g_app.num_iters + g_app.next_iteration;
  const double progress = total_iterations > 0
      ? 100.0 * static_cast<double>(completed) / total_iterations : 100.0;
  std::cout << "[HACC] Restored version " << version
            << " at kernel " << g_app.kernel_index
            << ", next iteration " << g_app.next_iteration
            << " (" << std::fixed << std::setprecision(1)
            << progress << "% complete)\n";
  return true;
}

bool checkpoint() {
  const int version = g_app.checkpoint_version + 1;
  g_app.checkpoint_version = version;

  timeval t_write_start, t_write_mid, t_write_end;
  gettimeofday(&t_write_start, nullptr);
  const int status = VELOC_Checkpoint(kVelocDataset, version);
  if (status != VELOC_SUCCESS) {
    std::cerr << "[HACC] VELOC_Checkpoint failed for version "
              << version << '\n';
    return false;
  }
  gettimeofday(&t_write_mid, nullptr);

  const int replay_status =
      reomp_replay_cr_request_checkpoint_version(version, "HACC");
  const int record_status =
      reomp_record_cr_request_checkpoint_version(version, "HACC");
  if (replay_status != 0 || record_status != 0) {
    std::cerr << "[HACC] ReOMP checkpoint failed for version "
              << version << " (replay=" << replay_status
              << ", record=" << record_status << ")\n";
    return false;
  }
  gettimeofday(&t_write_end, nullptr);
  print_checkpoint_timing(
      "WRITE", seconds_between(t_write_start, t_write_mid),
      seconds_between(t_write_mid, t_write_end));

  const int total_iterations = kKernelCount * g_app.num_iters;
  const int completed =
      g_app.kernel_index * g_app.num_iters + g_app.next_iteration;
  const double progress = total_iterations > 0
      ? 100.0 * static_cast<double>(completed) / total_iterations : 100.0;
  std::cout << "[HACC] Checkpoint version=" << version
            << " progress=" << completed << "/" << total_iterations
            << " (" << std::fixed << std::setprecision(1)
            << progress << "%)\n";
  std::cout.flush();
  return true;
}

bool run_kernel(int kernel_index, GravityForceKernelFunc force_kernel,
                const char *description) {
  if (kernel_index < g_app.kernel_index) {
    return true;
  }

  std::cout << "[HACC] Running " << description << " kernel\n";
  int begin = (kernel_index == g_app.kernel_index)
      ? g_app.next_iteration : 0;
  if (begin < 0 || begin > g_app.num_iters) {
    std::cerr << "[HACC] Invalid restored iteration " << begin << '\n';
    return false;
  }
  bool thread_count_reported = false;

  while (begin < g_app.num_iters) {
    const int interval = g_app.checkpoint_interval;
    const int end = interval > 0
        ? std::min(begin + interval, g_app.num_iters)
        : g_app.num_iters;
    float ax = 0.0f, ay = 0.0f, az = 0.0f;
    const std::clock_t start = std::clock();

#ifdef _OPENMP
#pragma omp parallel shared(thread_count_reported)
    {
#pragma omp master
      {
        if (!thread_count_reported) {
          std::cout << "[HACC] Actual OpenMP threads in " << description
                    << " kernel: " << omp_get_num_threads() << '\n';
          thread_count_reported = true;
        }
      }
#pragma omp for schedule(guided) lastprivate(ax, ay, az)
#endif
    for (int i = begin; i < end; ++i) {
      // Regenerate deterministic input from the iteration index on resume.
      unsigned int seed = static_cast<unsigned int>(i + 1);
      ax = ay = az = 0.0f;

      const int interaction_count =
          IListMin + rand32(seed) % (IListMax - IListMin);
      const int particle_count =
          PMin + rand32(seed) % (PMax - PMin);
      std::vector<float> px(particle_count), py(particle_count),
                         pz(particle_count);
      std::vector<float> x(interaction_count), y(interaction_count),
                         z(interaction_count), mass(interaction_count);

      for (int j = 0; j < particle_count; ++j) {
        px[j] = randflt(seed) * 0.5f * MaxSep;
        py[j] = randflt(seed) * 0.5f * MaxSep;
        pz[j] = randflt(seed) * 0.5f * MaxSep;
      }
      for (int j = 0; j < interaction_count; ++j) {
        x[j] = randflt(seed) * 0.5f * MaxSep
             + (0.5f + OffsetAdjFrac) * MaxSep;
        y[j] = randflt(seed) * 0.5f * MaxSep;
        z[j] = randflt(seed) * 0.5f * MaxSep;
        mass[j] = 1.0f + randflt(seed);
      }

      for (int j = 0; j < particle_count; ++j) {
        force_kernel(interaction_count, &x[0], &y[0], &z[0], &mass[0],
                     px[j], py[j], pz[j], MaxSep * MaxSep,
                     SofteningLen * SofteningLen, ax, ay, az);
      }
    }
#ifdef _OPENMP
    }
#endif

#ifndef VERIFICATION_OUTPUT_ONLY
    g_app.elapsed_seconds[kernel_index] +=
        static_cast<double>(std::clock() - start) / CLOCKS_PER_SEC;
#endif
    g_app.result[kernel_index][0] = ax;
    g_app.result[kernel_index][1] = ay;
    g_app.result[kernel_index][2] = az;

    // The worksharing loop's implicit barrier completes before this state
    // transition and the checkpoint request.
    if (end == g_app.num_iters) {
      g_app.kernel_index = kernel_index + 1;
      g_app.next_iteration = 0;
    } else {
      g_app.kernel_index = kernel_index;
      g_app.next_iteration = end;
    }

    const bool completed_full_interval =
        g_app.checkpoint_interval > 0 &&
        end - begin == g_app.checkpoint_interval;
    if (completed_full_interval && !checkpoint()) {
      return false;
    }
    begin = end;
  }
  return true;
}

void print_results() {
  const char *descriptions[kKernelCount] = {
      "4th Order", "5th Order", "6th Order"};
  for (int k = 0; k < kKernelCount; ++k) {
    std::cout << "Gravity Short-Range-Force Kernel ("
              << descriptions[k] << "): "
              << g_app.result[k][0] << " "
              << g_app.result[k][1] << " "
              << g_app.result[k][2];
#ifndef VERIFICATION_OUTPUT_ONLY
    std::cout << ": " << g_app.elapsed_seconds[k] << " s";
#endif
    std::cout << '\n';
  }
}

} // namespace

int main(int argc, char *argv[]) {
  timeval program_start, program_end;
  gettimeofday(&program_start, nullptr);

  if (argc < 2 || std::string(argv[1]) == "--help") {
    usage(argv[0]);
    return argc < 2 ? 1 : 0;
  }

  const char *config_path = argv[1];
  int requested_num_iters = 2000;
  int requested_checkpoint_interval = 100;
  bool num_iters_seen = false;
  bool checkpoint_interval_seen = false;
  for (int i = 2; i < argc; ++i) {
    if (std::string(argv[i]) == "--restore") {
      g_restore_requested = true;
    } else if (!num_iters_seen) {
      requested_num_iters = std::atoi(argv[i]);
      num_iters_seen = true;
    } else if (!checkpoint_interval_seen) {
      requested_checkpoint_interval = std::atoi(argv[i]);
      checkpoint_interval_seen = true;
    } else {
      usage(argv[0]);
      return 1;
    }
  }
  if (requested_num_iters <= 0 || requested_checkpoint_interval < 0) {
    usage(argv[0]);
    return 1;
  }

  g_app.num_iters = requested_num_iters;
  g_app.checkpoint_interval = requested_checkpoint_interval;
  std::cout << "[HACC] Checkpoint/restart mode: VELOC + ReOMP\n";
#ifdef _OPENMP
  std::cout << "Maximum OpenMP Threads: " << omp_get_max_threads() << '\n';
#endif

  if (!initialize_cr(config_path)) {
    finalize_cr();
    return 1;
  }
  if (g_restore_requested && !restore_checkpoint()) {
    finalize_cr();
    return 1;
  }

#ifdef HACC_TEST_RACE
  // Do not repeat the synthetic race after restart: the ReOMP state already
  // contains the events recorded before the checkpoint.
  if (!g_restore_requested) {
    std::cout << "[HACC] Running test-only ReOMP data-race hook\n";
    run_reomp_race_test();
  }
#endif

  std::cout << "Iterations per kernel: " << g_app.num_iters << '\n';

  const bool ok =
      run_kernel(0, GravityForceKernel4, "4th Order") &&
      run_kernel(1, GravityForceKernel5, "5th Order") &&
      run_kernel(2, GravityForceKernel6, "6th Order");
  if (!ok) {
    finalize_cr();
    return 1;
  }

  print_results();
  finalize_cr();
  gettimeofday(&program_end, nullptr);
  const double program_seconds = seconds_between(program_start, program_end);
  std::cout << "\033[32m" << std::fixed << std::setprecision(6)
            << "APP EXE TIME: " << program_seconds << " (s)\033[0m\n";
  return 0;
}
