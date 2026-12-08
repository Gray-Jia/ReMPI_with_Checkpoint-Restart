#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <omp.h>

#include <string>
#include <vector>

#include "mutil.h"
#include "reomp.h"
#include "reomp_config.h"
#include "reomp_gate_tid.h"
#include "reomp_replay_cr.h"

namespace {

static const uint32_t kCkptSchemaVersion = 2;
static const uint32_t kEndiannessTag = 0x01020304;
static const char kCkptMagic[8] = {'R','E','O','M','P','C','K','\0'};

struct ReompCkptHeader {
  char magic[8];
  uint32_t schema_version;
  uint32_t method;
  uint32_t mode;
  int32_t rank;
  uint32_t nthreads;
  uint32_t nlocks;
  uint64_t checkpoint_time_ns;
  uint32_t run_id_len;
  uint32_t build_id_len;
  uint32_t file_count;
  uint32_t checkpoint_version;
  uint32_t gate_state_size;
  uint32_t sizeof_int;
  uint32_t sizeof_size_t;
  uint32_t endianness;
};

struct ReompCkptFileEntry {
  uint32_t path_len;
  uint64_t size_bytes;
  uint64_t mtime_sec;
  uint64_t offset_bytes;
};

struct ReompGateClockStateHeader {
  int32_t current_tid;
  uint32_t nest_count;
  uint32_t clock_count;
};

struct ReompGateTidState {
  int32_t replay_thread_num;
  int32_t current_tid;
  int32_t nest_num;
};

static std::atomic<int> g_cr_initialized(0);
static std::atomic<int> g_pause_active(0);
static std::atomic<int> g_pause_requested(0);
static std::atomic<int> g_in_gate(0);
static std::atomic<int> g_in_reduction(0);
static std::atomic<long long> g_event_count(0);
static std::atomic<int> g_checkpoint_inflight(0);
static std::atomic<int> g_pending_checkpoint_version(0);
static std::atomic<int> g_last_checkpoint_version(0);
static std::atomic<int> g_last_checkpoint_status(0);

static int g_rank = 0;
static size_t g_num_locks = 0;
static int g_num_threads = 1;
static std::string g_ckpt_dir;
static std::string g_run_id;
static std::string g_restore_from;
static std::string g_hash_mode;
static long g_event_interval = 0;
static size_t g_min_remaining = 0;
static int g_enabled = 0;
static int g_ckpt_seq = 0;
static int g_run_id_explicit = 0;

extern "C" void reomp_gate_clock_export_state_for_cr(
  int* current_tid,
  int* nest_num,
  int nest_len,
  int* current_clocks,
  int clocks_len,
  int* scheduling_clocks,
  int sched_len);

extern "C" void reomp_gate_clock_import_state_for_cr(
  int current_tid,
  const int* nest_num,
  int nest_len,
  const int* current_clocks,
  int clocks_len,
  const int* scheduling_clocks,
  int sched_len);

extern "C" long reomp_gate_clock_get_offset_for_cr(int tid);
extern "C" int reomp_gate_clock_set_offset_for_cr(int tid, long offset);

extern "C" void reomp_gate_tid_export_state_for_cr(
  int* current_tid,
  int* nest_num,
  int* replay_thread_num);
extern "C" void reomp_gate_tid_import_state_for_cr(
  int current_tid,
  int nest_num,
  int replay_thread_num);
extern "C" long reomp_gate_tid_get_offset_for_cr();
extern "C" int reomp_gate_tid_set_offset_for_cr(long offset);

static uint64_t reomp_replay_cr_time_ns()
{
  struct timespec ts;
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void reomp_replay_cr_make_dir(const char* dir_path)
{
  struct stat st;
  if (stat(dir_path, &st) == 0) {
    if (S_ISDIR(st.st_mode)) {
      return;
    }
    MUTIL_ERR("Checkpoint path exists but is not a directory: %s", dir_path);
  }
  if (mkdir(dir_path, S_IRWXU) != 0) {
    if (errno != EEXIST) {
      MUTIL_ERR("Failed to create checkpoint directory: %s (%s)", dir_path, strerror(errno));
    }
  }
}

static int reomp_replay_cr_has_space(const char* dir_path, size_t min_remaining)
{
  if (min_remaining == 0) return 1;
  struct statvfs vfs;
  if (statvfs(dir_path, &vfs) != 0) {
    return 1;
  }
  unsigned long long available = (unsigned long long)vfs.f_bavail * (unsigned long long)vfs.f_frsize;
  return available >= (unsigned long long)min_remaining;
}

static std::string reomp_replay_cr_default_run_id()
{
  char buf[128];
  int pid = (int)getpid();
  uint64_t now_ns = reomp_replay_cr_time_ns();
  snprintf(buf, sizeof(buf), "run_%d_%d_%" PRIu64, g_rank, pid, now_ns);
  return std::string(buf);
}

static std::string reomp_replay_cr_ckpt_path_for_version(int version)
{
  char buf[512];
  snprintf(buf, sizeof(buf), "%s/reomp_ckpt_rank_%d_%s_v%d.ckpt",
           g_ckpt_dir.c_str(), g_rank, g_run_id.c_str(), version);
  return std::string(buf);
}

static std::string reomp_replay_cr_legacy_ckpt_path()
{
  char buf[512];
  snprintf(buf, sizeof(buf), "%s/reomp_ckpt_rank_%d_%s.ckpt",
           g_ckpt_dir.c_str(), g_rank, g_run_id.c_str());
  return std::string(buf);
}

static std::string reomp_replay_cr_latest_path()
{
  char buf[512];
  snprintf(buf, sizeof(buf), "%s/reomp_ckpt_rank_%d_%s.latest",
           g_ckpt_dir.c_str(), g_rank, g_run_id.c_str());
  return std::string(buf);
}

static std::string reomp_replay_cr_tmp_path(const std::string& ckpt_path)
{
  return ckpt_path + ".tmp";
}

static int reomp_replay_cr_write_latest(int version, const std::string& ckpt_path)
{
  const std::string latest_path = reomp_replay_cr_latest_path();
  const std::string tmp_path = reomp_replay_cr_tmp_path(latest_path);
  FILE* fp = fopen(tmp_path.c_str(), "w");
  if (fp == NULL) {
    return -1;
  }
  if (fprintf(fp, "%d\n%s\n", version, ckpt_path.c_str()) < 0) {
    fclose(fp);
    return -1;
  }
  fflush(fp);
  fsync(fileno(fp));
  fclose(fp);
  if (rename(tmp_path.c_str(), latest_path.c_str()) != 0) {
    return -1;
  }
  return 0;
}

static int reomp_replay_cr_read_latest(int* version, std::string& ckpt_path)
{
  const std::string latest_path = reomp_replay_cr_latest_path();
  FILE* fp = fopen(latest_path.c_str(), "r");
  if (fp == NULL) {
    return -1;
  }

  int parsed_version = 0;
  char path_buf[512];
  if (fscanf(fp, "%d\n%511[^\n]", &parsed_version, path_buf) != 2) {
    fclose(fp);
    return -1;
  }
  fclose(fp);

  if (version != NULL) {
    *version = parsed_version;
  }
  ckpt_path = path_buf;
  return 0;
}

static void reomp_replay_cr_write_string(FILE* fp, const std::string& s)
{
  if (s.empty()) return;
  if (fwrite(s.data(), 1, s.size(), fp) != s.size()) {
    MUTIL_ERR("Failed to write checkpoint string");
  }
}

static void reomp_replay_cr_write_header(FILE* fp, const ReompCkptHeader& header)
{
  if (fwrite(&header, sizeof(header), 1, fp) != 1) {
    MUTIL_ERR("Failed to write checkpoint header");
  }
}

static void reomp_replay_cr_write_file_entry(FILE* fp, const ReompCkptFileEntry& entry)
{
  if (fwrite(&entry, sizeof(entry), 1, fp) != 1) {
    MUTIL_ERR("Failed to write checkpoint file entry");
  }
}

static void reomp_replay_cr_write_gate_state_clock(FILE* fp, int total_locks)
{
  ReompGateClockStateHeader header;
  std::vector<int> nest_num(g_num_threads, 0);
  std::vector<int> current_clocks(total_locks, 0);
  std::vector<int> scheduling_clocks(total_locks, 0);
  int current_tid = -1;

  reomp_gate_clock_export_state_for_cr(
    &current_tid,
    nest_num.data(), (int)nest_num.size(),
    current_clocks.data(), (int)current_clocks.size(),
    scheduling_clocks.data(), (int)scheduling_clocks.size());

  header.current_tid = current_tid;
  header.nest_count = (uint32_t)nest_num.size();
  header.clock_count = (uint32_t)current_clocks.size();

  if (fwrite(&header, sizeof(header), 1, fp) != 1) {
    MUTIL_ERR("Failed to write gate clock header");
  }
  if (!nest_num.empty() && fwrite(nest_num.data(), sizeof(int), nest_num.size(), fp) != nest_num.size()) {
    MUTIL_ERR("Failed to write gate clock nest_num");
  }
  if (!current_clocks.empty() && fwrite(current_clocks.data(), sizeof(int), current_clocks.size(), fp) != current_clocks.size()) {
    MUTIL_ERR("Failed to write gate clock current_clocks");
  }
  if (!scheduling_clocks.empty() && fwrite(scheduling_clocks.data(), sizeof(int), scheduling_clocks.size(), fp) != scheduling_clocks.size()) {
    MUTIL_ERR("Failed to write gate clock scheduling_clocks");
  }
}

static void reomp_replay_cr_write_gate_state_tid(FILE* fp)
{
  ReompGateTidState state;
  reomp_gate_tid_export_state_for_cr(&state.current_tid, &state.nest_num, &state.replay_thread_num);
  if (fwrite(&state, sizeof(state), 1, fp) != 1) {
    MUTIL_ERR("Failed to write gate tid state");
  }
}

static void reomp_replay_cr_collect_file_entries(
  std::vector<std::string>& paths,
  std::vector<ReompCkptFileEntry>& entries)
{
  paths.clear();
  entries.clear();

  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    char path_buf[512];
    if (reomp_gate_tid_get_record_path(path_buf, sizeof(path_buf)) != 0) {
      MUTIL_ERR("Failed to get the TID record file path");
    }
    struct stat st;
    if (stat(path_buf, &st) != 0) {
      MUTIL_ERR("Record file not found: %s", path_buf);
    }

    ReompCkptFileEntry entry;
    entry.path_len = (uint32_t)strlen(path_buf);
    entry.size_bytes = (uint64_t)st.st_size;
    entry.mtime_sec = (uint64_t)st.st_mtime;
    entry.offset_bytes = (uint64_t)reomp_gate_tid_get_offset_for_cr();

    paths.push_back(path_buf);
    entries.push_back(entry);
    return;
  }

  for (int tid = 0; tid < g_num_threads; tid++) {
    char path_buf[512];
    snprintf(path_buf, sizeof(path_buf), REOMP_PATH_FORMAT, reomp_config.record_dir, g_rank, tid);
    struct stat st;
    if (stat(path_buf, &st) != 0) {
      MUTIL_ERR("Record file not found: %s", path_buf);
    }

    ReompCkptFileEntry entry;
    entry.path_len = (uint32_t)strlen(path_buf);
    entry.size_bytes = (uint64_t)st.st_size;
    entry.mtime_sec = (uint64_t)st.st_mtime;
    entry.offset_bytes = (uint64_t)reomp_gate_clock_get_offset_for_cr(tid);

    paths.push_back(path_buf);
    entries.push_back(entry);
  }
}

static int reomp_replay_cr_write_checkpoint(int version)
{
  if (!reomp_replay_cr_has_space(g_ckpt_dir.c_str(), g_min_remaining)) {
    MUTIL_DBG("Skip checkpoint due to low space: min_remaining=%zu", g_min_remaining);
    return -1;
  }

  std::vector<std::string> paths;
  std::vector<ReompCkptFileEntry> entries;
  reomp_replay_cr_collect_file_entries(paths, entries);

  const std::string ckpt_path = reomp_replay_cr_ckpt_path_for_version(version);
  const std::string tmp_path = reomp_replay_cr_tmp_path(ckpt_path);

  FILE* fp = fopen(tmp_path.c_str(), "wb");
  if (fp == NULL) {
    MUTIL_ERR("Failed to open checkpoint file for write: %s", tmp_path.c_str());
  }

  const int total_locks = (int)g_num_locks + REOMP_RR_LOCK_DATARACE_BEGIN;

  uint32_t gate_state_size = 0;
  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    gate_state_size = (uint32_t)sizeof(ReompGateTidState);
  } else {
    gate_state_size = (uint32_t)(sizeof(ReompGateClockStateHeader) +
      sizeof(int) * g_num_threads +
      sizeof(int) * total_locks * 2);
  }

  ReompCkptHeader header;
  memset(&header, 0, sizeof(header));
  memcpy(header.magic, kCkptMagic, sizeof(header.magic));
  header.schema_version = kCkptSchemaVersion;
  header.method = (uint32_t)reomp_config.method;
  header.mode = (uint32_t)reomp_config.mode;
  header.rank = g_rank;
  header.nthreads = (uint32_t)g_num_threads;
  header.nlocks = (uint32_t)g_num_locks;
  header.checkpoint_time_ns = reomp_replay_cr_time_ns();
  header.run_id_len = (uint32_t)g_run_id.size();
  header.build_id_len = 0;
  header.file_count = (uint32_t)entries.size();
  header.checkpoint_version = (uint32_t)version;
  header.gate_state_size = gate_state_size;
  header.sizeof_int = (uint32_t)sizeof(int);
  header.sizeof_size_t = (uint32_t)sizeof(size_t);
  header.endianness = kEndiannessTag;

  reomp_replay_cr_write_header(fp, header);
  reomp_replay_cr_write_string(fp, g_run_id);

  for (size_t i = 0; i < entries.size(); i++) {
    reomp_replay_cr_write_file_entry(fp, entries[i]);
    reomp_replay_cr_write_string(fp, paths[i]);
  }

  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    reomp_replay_cr_write_gate_state_tid(fp);
  } else {
    reomp_replay_cr_write_gate_state_clock(fp, total_locks);
  }

  fflush(fp);
  fsync(fileno(fp));
  fclose(fp);

  if (rename(tmp_path.c_str(), ckpt_path.c_str()) != 0) {
    MUTIL_ERR("Failed to rename checkpoint file: %s -> %s", tmp_path.c_str(), ckpt_path.c_str());
  }
  if (reomp_replay_cr_write_latest(version, ckpt_path) != 0) {
    MUTIL_ERR("Failed to update latest checkpoint manifest: %s", reomp_replay_cr_latest_path().c_str());
  }

  g_ckpt_seq++;
  g_last_checkpoint_version.store(version);
  return 0;
}

static int reomp_replay_cr_read_string(FILE* fp, uint32_t len, std::string& out)
{
  out.clear();
  if (len == 0) return 0;
  out.resize(len);
  if (fread(&out[0], 1, len, fp) != len) {
    return -1;
  }
  return 0;
}

static int reomp_replay_cr_read_header(FILE* fp, ReompCkptHeader& header)
{
  if (fread(&header, sizeof(header), 1, fp) != 1) {
    return -1;
  }
  return 0;
}

static int reomp_replay_cr_validate_file_entry(const ReompCkptFileEntry& entry, const std::string& path)
{
  struct stat st;
  if (stat(path.c_str(), &st) != 0) {
    return -1;
  }
  if ((uint64_t)st.st_size != entry.size_bytes) {
    return -1;
  }
  if ((uint64_t)st.st_mtime != entry.mtime_sec) {
    return -1;
  }
  return 0;
}

static int reomp_replay_cr_restore_from_path(const std::string& ckpt_path, int expected_version)
{
  FILE* fp = fopen(ckpt_path.c_str(), "rb");
  if (fp == NULL) {
    return -1;
  }

  ReompCkptHeader header;
  if (reomp_replay_cr_read_header(fp, header) != 0) {
    fclose(fp);
    return -1;
  }

  if (memcmp(header.magic, kCkptMagic, sizeof(header.magic)) != 0) {
    fclose(fp);
    return -1;
  }
  if (header.schema_version != kCkptSchemaVersion) {
    fclose(fp);
    return -1;
  }
  if (header.rank != g_rank) {
    fclose(fp);
    return -1;
  }
  if (header.mode != (uint32_t)REOMP_ENV_MODE_REPLAY) {
    fclose(fp);
    return -1;
  }
  if (header.method != (uint32_t)reomp_config.method) {
    fclose(fp);
    return -1;
  }
  if (header.nthreads != (uint32_t)g_num_threads) {
    g_num_threads = (int)header.nthreads;
  }
  if (header.nlocks != (uint32_t)g_num_locks) {
    fclose(fp);
    return -1;
  }
  if (header.sizeof_int != sizeof(int) || header.sizeof_size_t != sizeof(size_t)) {
    fclose(fp);
    return -1;
  }
  if (header.endianness != kEndiannessTag) {
    fclose(fp);
    return -1;
  }
  if (expected_version > 0 && header.checkpoint_version != (uint32_t)expected_version) {
    fclose(fp);
    return -1;
  }
  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    if (header.file_count != 1) {
      fclose(fp);
      return -1;
    }
  } else if (header.file_count != (uint32_t)g_num_threads) {
    if (header.file_count > 0) {
      g_num_threads = (int)header.file_count;
    }
  }

  std::string run_id;
  if (reomp_replay_cr_read_string(fp, header.run_id_len, run_id) != 0) {
    fclose(fp);
    return -1;
  }
  if (!g_run_id.empty() && run_id != g_run_id) {
    fclose(fp);
    return -1;
  }

  std::vector<ReompCkptFileEntry> entries;
  std::vector<std::string> paths;
  entries.resize(header.file_count);
  paths.resize(header.file_count);

  for (uint32_t i = 0; i < header.file_count; i++) {
    if (fread(&entries[i], sizeof(ReompCkptFileEntry), 1, fp) != 1) {
      fclose(fp);
      return -1;
    }
    if (reomp_replay_cr_read_string(fp, entries[i].path_len, paths[i]) != 0) {
      fclose(fp);
      return -1;
    }
    if (reomp_replay_cr_validate_file_entry(entries[i], paths[i]) != 0) {
      fclose(fp);
      return -1;
    }
  }

  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    ReompGateTidState state;
    if (fread(&state, sizeof(state), 1, fp) != 1) {
      fclose(fp);
      return -1;
    }
    if (!entries.empty()) {
      if (reomp_gate_tid_set_offset_for_cr((long)entries[0].offset_bytes) != 0) {
        fclose(fp);
        return -1;
      }
    }
    reomp_gate_tid_import_state_for_cr(state.current_tid, state.nest_num, state.replay_thread_num);
  } else {
    ReompGateClockStateHeader gate_header;
    if (fread(&gate_header, sizeof(gate_header), 1, fp) != 1) {
      fclose(fp);
      return -1;
    }

    if (gate_header.nest_count != (uint32_t)g_num_threads) {
      fclose(fp);
      return -1;
    }

    const int total_locks = (int)g_num_locks + REOMP_RR_LOCK_DATARACE_BEGIN;
    if (gate_header.clock_count != (uint32_t)total_locks) {
      fclose(fp);
      return -1;
    }

    std::vector<int> nest_num(g_num_threads, 0);
    std::vector<int> current_clocks(total_locks, 0);
    std::vector<int> scheduling_clocks(total_locks, 0);

    if (fread(nest_num.data(), sizeof(int), nest_num.size(), fp) != nest_num.size()) {
      fclose(fp);
      return -1;
    }
    if (fread(current_clocks.data(), sizeof(int), current_clocks.size(), fp) != current_clocks.size()) {
      fclose(fp);
      return -1;
    }
    if (fread(scheduling_clocks.data(), sizeof(int), scheduling_clocks.size(), fp) != scheduling_clocks.size()) {
      fclose(fp);
      return -1;
    }

    for (int tid = 0; tid < (int)entries.size(); tid++) {
      if (reomp_gate_clock_set_offset_for_cr(tid, (long)entries[tid].offset_bytes) != 0) {
        fclose(fp);
        return -1;
      }
    }

    reomp_gate_clock_import_state_for_cr(
      gate_header.current_tid,
      nest_num.data(), (int)nest_num.size(),
      current_clocks.data(), (int)current_clocks.size(),
      scheduling_clocks.data(), (int)scheduling_clocks.size());
  }

  fclose(fp);
  g_last_checkpoint_version.store((int)header.checkpoint_version);
  return 0;
}

static void reomp_replay_cr_maybe_checkpoint()
{
  if (!g_enabled) return;
  if (!g_pause_requested.load()) return;
  if (g_in_gate.load() != 0) {
    MUTIL_PRT("replay_maybe_checkpoint: skip (g_in_gate=%d)", g_in_gate.load());
    return;
  }

  int expected = 0;
  if (!g_pause_active.compare_exchange_strong(expected, 1)) {
    MUTIL_PRT("replay_maybe_checkpoint: skip (CAS g_pause_active failed)");
    return;
  }

  g_checkpoint_inflight.store(1);
  int version = g_pending_checkpoint_version.load();
  if (version <= 0) {
    version = g_ckpt_seq + 1;
  }
  int status = reomp_replay_cr_write_checkpoint(version);
  g_last_checkpoint_status.store(status);
  g_checkpoint_inflight.store(0);
  g_pause_requested.store(0);
  g_pending_checkpoint_version.store(0);
  g_pause_active.store(0);
}

static int reomp_replay_cr_is_enabled()
{
  if (reomp_config.mode != REOMP_ENV_MODE_REPLAY) return 0;
  return reomp_config.replay_ckpt_enable && !reomp_config.replay_ckpt_legacy;
}

} // namespace

void reomp_replay_cr_init(int control, size_t num_locks)
{
  (void)control;
  if (g_cr_initialized.load()) return;
  g_enabled = reomp_replay_cr_is_enabled();
  if (!g_enabled) {
    g_cr_initialized.store(1);
    return;
  }

  g_num_locks = num_locks;
  g_num_threads = omp_get_max_threads();
  g_ckpt_dir = reomp_config.replay_ckpt_dir ? reomp_config.replay_ckpt_dir : "reomp_ckpt";
  g_event_interval = reomp_config.replay_ckpt_event_interval;
  g_restore_from = reomp_config.replay_restore_from ? reomp_config.replay_restore_from : "latest";
  g_hash_mode = reomp_config.replay_ckpt_hash ? reomp_config.replay_ckpt_hash : "none";
  g_min_remaining = reomp_config.replay_ckpt_min_remaining;

  g_rank = mutil_my_rank;
  if (reomp_config.replay_ckpt_run_id && strlen(reomp_config.replay_ckpt_run_id) > 0) {
    g_run_id = reomp_config.replay_ckpt_run_id;
    g_run_id_explicit = 1;
  } else {
    g_run_id = reomp_replay_cr_default_run_id();
    g_run_id_explicit = 0;
  }

  reomp_replay_cr_make_dir(g_ckpt_dir.c_str());

  if (g_hash_mode != "none") {
    MUTIL_ERR("Unsupported REOMP_REPLAY_CKPT_HASH: %s", g_hash_mode.c_str());
  }

  g_cr_initialized.store(1);
  return;
}

void reomp_replay_cr_finalize()
{
  if (!g_cr_initialized.load()) return;
  g_pause_requested.store(0);
  g_pause_active.store(0);
  g_cr_initialized.store(0);
}

void reomp_replay_cr_on_mpi_init(int rank)
{
  g_rank = rank;
}

void reomp_replay_cr_wait_if_paused()
{
  if (!g_enabled) return;
  while (g_pause_active.load()) {
    sched_yield();
  }
}

void reomp_replay_cr_on_gate_in()
{
  if (!g_enabled) return;
  reomp_replay_cr_wait_if_paused();
  g_in_gate.fetch_add(1);
  int cur_threads = omp_get_num_threads();
  g_num_threads = cur_threads;
}

void reomp_replay_cr_on_gate_out()
{
  if (!g_enabled) return;
  g_in_gate.fetch_sub(1);

  if (g_event_interval > 0) {
    long long count = g_event_count.fetch_add(1) + 1;
    if ((count % g_event_interval) == 0) {
      g_pause_requested.store(1);
    }
  }

  reomp_replay_cr_maybe_checkpoint();
}

void reomp_replay_cr_on_reduce_begin()
{
  if (!g_enabled) return;
  reomp_replay_cr_wait_if_paused();
  g_in_reduction.fetch_add(1);
}

void reomp_replay_cr_on_reduce_end()
{
  if (!g_enabled) return;
  g_in_reduction.fetch_sub(1);
  reomp_replay_cr_maybe_checkpoint();
}

int reomp_replay_cr_request_checkpoint(const char* reason)
{
  return reomp_replay_cr_request_checkpoint_version(0, reason);
}

int reomp_replay_cr_request_checkpoint_version(int version, const char* reason)
{
  if (!g_enabled) return 0;
  if (reason != NULL) {
    MUTIL_DBG("Replay checkpoint requested: %s", reason);
  }
  if (version <= 0) {
    version = g_ckpt_seq + 1;
  }
  g_pending_checkpoint_version.store(version);
  g_pause_requested.store(1);
  reomp_replay_cr_maybe_checkpoint();
  if (g_last_checkpoint_version.load() == version) {
    MUTIL_PRT("replay_request_checkpoint v=%d: maybe_checkpoint succeeded immediately", version);
    return g_last_checkpoint_status.load();
  }

  MUTIL_PRT("replay_request_checkpoint v=%d: maybe_checkpoint returned early, retrying (g_in_gate=%d g_in_reduction=%d)",
            version, g_in_gate.load(), g_in_reduction.load());
  for (int retry = 0; retry < 1000; retry++) {
    if (g_in_gate.load() == 0) {
      int expected = 0;
      if (g_pause_active.compare_exchange_strong(expected, 1)) {
        MUTIL_PRT("replay_request_checkpoint v=%d: forcing write_checkpoint (retry=%d)", version, retry);
        g_checkpoint_inflight.store(1);
        int v = g_pending_checkpoint_version.load();
        if (v <= 0) v = g_ckpt_seq + 1;
        int status = reomp_replay_cr_write_checkpoint(v);
        g_last_checkpoint_status.store(status);
        g_checkpoint_inflight.store(0);
        g_pause_requested.store(0);
        g_pending_checkpoint_version.store(0);
        g_pause_active.store(0);
        if (g_last_checkpoint_version.load() == version) {
          MUTIL_PRT("replay_request_checkpoint v=%d: forced write OK", version);
          return g_last_checkpoint_status.load();
        }
        MUTIL_PRT("replay_request_checkpoint v=%d: forced write failed (status=%d)", version, status);
      }
    }
    sched_yield();
  }
  MUTIL_PRT("replay_request_checkpoint v=%d: retry exhausted, giving up", version);
  return 1;
}

int reomp_replay_cr_restore()
{
  return reomp_replay_cr_restore_version(0);
}

int reomp_replay_cr_restore_version(int version)
{
  if (!g_enabled) return 0;

  std::string path;
  if (g_restore_from == "latest" && version > 0) {
    if (!g_run_id_explicit) {
      MUTIL_ERR("REOMP_REPLAY_CKPT_RUN_ID is required when restoring a versioned latest checkpoint");
    }
    path = reomp_replay_cr_ckpt_path_for_version(version);
  } else if (g_restore_from == "latest") {
    if (!g_run_id_explicit) {
      MUTIL_ERR("REOMP_REPLAY_CKPT_RUN_ID is required when restoring latest checkpoint");
    }
    int latest_version = 0;
    if (reomp_replay_cr_read_latest(&latest_version, path) != 0) {
      path = reomp_replay_cr_legacy_ckpt_path();
    } else if (version <= 0) {
      version = latest_version;
    }
  } else {
    path = g_restore_from;
  }

  if (reomp_replay_cr_restore_from_path(path, version) != 0) {
    MUTIL_ERR("ReOMP checkpoint invalid or not found: %s", path.c_str());
  }
  return 0;
}
