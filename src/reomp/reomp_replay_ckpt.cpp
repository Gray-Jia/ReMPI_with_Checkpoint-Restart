#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <time.h>
#include <limits.h>

#include <vector>
#include <string>
#include <algorithm>

#include <omp.h>
#include <mpi.h>

#include "reomp.h"
#include "reomp_config.h"
#include "reomp_gate_clock.h"
#include "reomp_gate_tid.h"
#include "reomp_replay_ckpt.h"
#include "mutil.h"

#define REOMP_CKPT_MAGIC (0x52434b31U)
#define REOMP_CKPT_SCHEMA_VERSION (1U)

struct reomp_ckpt_header_t {
  uint32_t magic;
  uint32_t schema_version;
  uint32_t method;
  uint32_t mode;
  int32_t rank;
  uint32_t omp_num_threads;
  uint32_t num_locks;
  uint32_t num_files;
  uint32_t endianness;
  uint32_t sizeof_int;
  uint32_t sizeof_size_t;
  uint64_t checkpoint_time_ns;
  uint64_t payload_size;
};

struct reomp_ckpt_file_state_t {
  char path[PATH_MAX];
  uint64_t size;
  int64_t mtime;
  int64_t offset;
};

static int g_ckpt_initialized = 0;
static int g_ckpt_restore_attempted = 0;
static int g_ckpt_pending = 0;
static uint64_t g_ckpt_event_count = 0;
static int g_ckpt_next_slot_a = 1;
static omp_lock_t g_ckpt_lock;
static uint64_t g_ckpt_min_remaining_bytes = 65536ULL;

#define REOMP_ENV_NAME_REPLAY_CKPT_MIN_REMAINING "REOMP_REPLAY_CKPT_MIN_REMAINING"

static uint64_t reomp_ckpt_now_ns()
{
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int reomp_ckpt_is_little_endian()
{
  uint32_t x = 1;
  return *((uint8_t*)(&x));
}

static uint64_t reomp_ckpt_checksum(const uint8_t *data, size_t len)
{
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < len; i++) {
    h ^= (uint64_t)data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static void reomp_ckpt_append(std::vector<uint8_t> &buf, const void *p, size_t n)
{
  const uint8_t *b = (const uint8_t*)p;
  buf.insert(buf.end(), b, b + n);
}

static int reomp_ckpt_get_rank()
{
  int mpi_flag = 0;
  int rank = 0;
  MPI_Initialized(&mpi_flag);
  if (mpi_flag) {
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
  }
  return rank;
}

static int reomp_ckpt_is_supported_method(int method)
{
  return method == REOMP_ENV_METHOD_CLOCK_CONCURRENT ||
         method == REOMP_ENV_METHOD_CLOCK ||
         method == REOMP_ENV_METHOD_TID ||
         method == REOMP_ENV_METHOD_SCLOCK;
}

static size_t reomp_ckpt_get_num_locks()
{
  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    return reomp_gate_tid_get_num_locks();
  }
  return reomp_gate_clock_get_num_locks();
}

static int reomp_ckpt_fill_file_states(std::vector<reomp_ckpt_file_state_t> &files, int nthreads)
{
  files.clear();
  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    reomp_ckpt_file_state_t st;
    struct stat sb;
    memset(&st, 0, sizeof(st));
    if (reomp_gate_tid_get_record_path(st.path, sizeof(st.path)) != 0) return -1;
    if (stat(st.path, &sb) != 0) {
      MUTIL_ERR("checkpoint failed to stat record file: %s (%s)", st.path, strerror(errno));
    }
    st.size = (uint64_t)sb.st_size;
    st.mtime = (int64_t)sb.st_mtime;
    st.offset = (int64_t)reomp_gate_tid_get_shared_offset();
    files.push_back(st);
    return 0;
  }

  for (int tid = 0; tid < nthreads; tid++) {
    reomp_ckpt_file_state_t st;
    struct stat sb;
    memset(&st, 0, sizeof(st));
    if (reomp_gate_clock_get_record_path(tid, st.path, sizeof(st.path)) != 0) return -1;
    if (stat(st.path, &sb) != 0) {
      MUTIL_ERR("checkpoint failed to stat record file: %s (%s)", st.path, strerror(errno));
    }
    st.size = (uint64_t)sb.st_size;
    st.mtime = (int64_t)sb.st_mtime;
    st.offset = (int64_t)reomp_gate_clock_get_file_offset(tid);
    files.push_back(st);
  }
  return 0;
}

static void reomp_ckpt_validate_file_identity_or_die(const std::vector<reomp_ckpt_file_state_t> &files)
{
  for (size_t i = 0; i < files.size(); i++) {
    struct stat sb;
    if (stat(files[i].path, &sb) != 0) {
      MUTIL_ERR("restore failed: record file missing: %s", files[i].path);
    }
    if ((uint64_t)sb.st_size != files[i].size || (int64_t)sb.st_mtime != files[i].mtime) {
      MUTIL_ERR("restore failed: record file identity mismatch: %s", files[i].path);
    }
  }
}

static int reomp_ckpt_restore_offsets(const std::vector<reomp_ckpt_file_state_t> &files)
{
  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    if (files.empty()) return -1;
    return reomp_gate_tid_set_shared_offset((long)files[0].offset);
  }
  for (size_t i = 0; i < files.size(); i++) {
    if (reomp_gate_clock_set_file_offset((int)i, (long)files[i].offset) != 0) {
      return -1;
    }
  }
  return 0;
}

static int reomp_ckpt_serialize(std::vector<uint8_t> &out)
{
  std::vector<reomp_ckpt_file_state_t> files;
  reomp_ckpt_header_t header;
  int rank = reomp_ckpt_get_rank();
  int nthreads = omp_get_max_threads();
  size_t nlocks = reomp_ckpt_get_num_locks();

  if (!reomp_ckpt_is_supported_method(reomp_config.method)) {
    return -1;
  }

  if (reomp_ckpt_fill_file_states(files, nthreads) != 0) {
    return -1;
  }

  memset(&header, 0, sizeof(header));
  header.magic = REOMP_CKPT_MAGIC;
  header.schema_version = REOMP_CKPT_SCHEMA_VERSION;
  header.method = (uint32_t)reomp_config.method;
  header.mode = (uint32_t)reomp_config.mode;
  header.rank = (int32_t)rank;
  header.omp_num_threads = (uint32_t)nthreads;
  header.num_locks = (uint32_t)nlocks;
  header.num_files = (uint32_t)files.size();
  header.endianness = (uint32_t)reomp_ckpt_is_little_endian();
  header.sizeof_int = (uint32_t)sizeof(int);
  header.sizeof_size_t = (uint32_t)sizeof(size_t);
  header.checkpoint_time_ns = reomp_ckpt_now_ns();

  out.clear();
  reomp_ckpt_append(out, &header, sizeof(header));

  for (size_t i = 0; i < files.size(); i++) {
    uint32_t path_len = (uint32_t)strnlen(files[i].path, PATH_MAX);
    reomp_ckpt_append(out, &path_len, sizeof(path_len));
    reomp_ckpt_append(out, files[i].path, path_len);
    reomp_ckpt_append(out, &files[i].size, sizeof(files[i].size));
    reomp_ckpt_append(out, &files[i].mtime, sizeof(files[i].mtime));
    reomp_ckpt_append(out, &files[i].offset, sizeof(files[i].offset));
  }

  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    int replay_thread_num = reomp_gate_tid_get_replay_thread_num();
    int current_tid = reomp_gate_tid_get_current_tid();
    int nest_num = reomp_gate_tid_get_nest_num();
    reomp_ckpt_append(out, &replay_thread_num, sizeof(replay_thread_num));
    reomp_ckpt_append(out, &current_tid, sizeof(current_tid));
    reomp_ckpt_append(out, &nest_num, sizeof(nest_num));
  } else {
    int current_tid = reomp_gate_clock_get_current_tid();
    reomp_ckpt_append(out, &current_tid, sizeof(current_tid));
    for (int tid = 0; tid < nthreads; tid++) {
      int v = reomp_gate_clock_get_nest_num(tid);
      reomp_ckpt_append(out, &v, sizeof(v));
    }
    for (size_t lock_id = 0; lock_id < nlocks; lock_id++) {
      int v = reomp_gate_clock_get_current_clock(lock_id);
      reomp_ckpt_append(out, &v, sizeof(v));
    }
    for (size_t lock_id = 0; lock_id < nlocks; lock_id++) {
      int v = reomp_gate_clock_get_scheduling_clock(lock_id);
      reomp_ckpt_append(out, &v, sizeof(v));
    }
  }

  ((reomp_ckpt_header_t*)&out[0])->payload_size = (uint64_t)(out.size() - sizeof(reomp_ckpt_header_t));

  uint64_t checksum = reomp_ckpt_checksum(&out[0], out.size());
  reomp_ckpt_append(out, &checksum, sizeof(checksum));
  return 0;
}

static int reomp_ckpt_write_file_atomic(const char *target_path, const std::vector<uint8_t> &blob)
{
  int fd;
  std::string tmp = std::string(target_path) + ".tmp";
  fd = open(tmp.c_str(), O_CREAT | O_TRUNC | O_WRONLY, S_IRUSR | S_IWUSR);
  if (fd < 0) return -1;

  size_t left = blob.size();
  const uint8_t *p = &blob[0];
  while (left > 0) {
    ssize_t n = write(fd, p, left);
    if (n < 0) {
      close(fd);
      return -1;
    }
    p += n;
    left -= (size_t)n;
  }

  if (fsync(fd) != 0) {
    close(fd);
    return -1;
  }
  close(fd);

  if (rename(tmp.c_str(), target_path) != 0) {
    return -1;
  }
  return 0;
}

static int reomp_ckpt_is_safe_control(int control)
{
  return control == REOMP_GATE_OUT ||
         control == REOMP_AFT_CRITICAL_END ||
         control == REOMP_AFT_REDUCE_END;
}

static int reomp_ckpt_should_count_event(int control)
{
  return control == REOMP_GATE_OUT ||
         control == REOMP_AFT_CRITICAL_END ||
         control == REOMP_AFT_REDUCE_END;
}

static void reomp_ckpt_get_rank_tid_file_prefix(char *buf, size_t buf_len)
{
  int rank = reomp_ckpt_get_rank();
  int pid = (int)getpid();
  int tid = omp_get_thread_num();
  snprintf(buf, buf_len, "%s/reomp-rank_%d-pid_%d-tid_%d.ckpt", reomp_config.replay_ckpt_dir, rank, pid, tid);
}

static int reomp_ckpt_save_now()
{
  std::vector<uint8_t> blob;
  char file_prefix[PATH_MAX];
  char target[PATH_MAX];

  if (reomp_ckpt_serialize(blob) != 0) return -1;

  reomp_ckpt_get_rank_tid_file_prefix(file_prefix, sizeof(file_prefix));
  snprintf(target, sizeof(target), "%s.%c", file_prefix, g_ckpt_next_slot_a ? 'A' : 'B');
  g_ckpt_next_slot_a = !g_ckpt_next_slot_a;

  if (reomp_ckpt_write_file_atomic(target, blob) != 0) {
    MUTIL_ERR("checkpoint write failed: %s (%s)", target, strerror(errno));
  }
  return 0;
}

static int reomp_ckpt_read_file(const char *path, std::vector<uint8_t> &blob)
{
  FILE *fp;
  long sz;
  fp = fopen(path, "rb");
  if (fp == NULL) return -1;
  if (fseek(fp, 0, SEEK_END) != 0) {
    fclose(fp);
    return -1;
  }
  sz = ftell(fp);
  if (sz <= 0) {
    fclose(fp);
    return -1;
  }
  if (fseek(fp, 0, SEEK_SET) != 0) {
    fclose(fp);
    return -1;
  }

  blob.resize((size_t)sz);
  if (fread(&blob[0], 1, (size_t)sz, fp) != (size_t)sz) {
    fclose(fp);
    return -1;
  }
  fclose(fp);
  return 0;
}

static int reomp_ckpt_blob_is_restartable(const std::vector<uint8_t> &blob,
                                          uint64_t *min_remaining_bytes,
                                          char *reason,
                                          size_t reason_len)
{
  const uint8_t *p;
  const uint8_t *end;
  reomp_ckpt_header_t header;
  uint64_t checksum_expected;
  uint64_t checksum_actual;
  uint32_t readable_files = 0;
  uint64_t min_remain = (uint64_t)-1;

#define REOMP_CKPT_SET_REASON(fmt, ...)                          \
  do {                                                            \
    if (reason != NULL && reason_len > 0) {                      \
      snprintf(reason, reason_len, fmt, ## __VA_ARGS__);         \
    }                                                             \
  } while (0)

  if (blob.size() < sizeof(reomp_ckpt_header_t) + sizeof(uint64_t)) {
    REOMP_CKPT_SET_REASON("blob too small");
    return 0;
  }

  memcpy(&checksum_expected, &blob[blob.size() - sizeof(uint64_t)], sizeof(uint64_t));
  checksum_actual = reomp_ckpt_checksum(&blob[0], blob.size() - sizeof(uint64_t));
  if (checksum_expected != checksum_actual) {
    REOMP_CKPT_SET_REASON("checksum mismatch");
    return 0;
  }

  memcpy(&header, &blob[0], sizeof(header));
  if (header.magic != REOMP_CKPT_MAGIC || header.schema_version != REOMP_CKPT_SCHEMA_VERSION) {
    REOMP_CKPT_SET_REASON("bad magic/version");
    return 0;
  }
  if ((int)header.mode != REOMP_ENV_MODE_REPLAY) {
    REOMP_CKPT_SET_REASON("mode is not replay: %u", header.mode);
    return 0;
  }
  if ((int)header.method != reomp_config.method) {
    REOMP_CKPT_SET_REASON("method mismatch ckpt=%u runtime=%d", header.method, reomp_config.method);
    return 0;
  }

  p = &blob[sizeof(reomp_ckpt_header_t)];
  end = &blob[blob.size() - sizeof(uint64_t)];

  for (uint32_t i = 0; i < header.num_files; i++) {
    uint32_t path_len;
    uint64_t size;
    int64_t mtime;
    int64_t offset;

    if (p + sizeof(path_len) > end) {
      REOMP_CKPT_SET_REASON("truncated: file path_len");
      return 0;
    }
    memcpy(&path_len, p, sizeof(path_len));
    p += sizeof(path_len);

    if (path_len == 0 || path_len >= PATH_MAX) {
      REOMP_CKPT_SET_REASON("invalid path_len");
      return 0;
    }
    if (p + path_len + sizeof(size) + sizeof(mtime) + sizeof(offset) > end) {
      REOMP_CKPT_SET_REASON("truncated: file state");
      return 0;
    }

    p += path_len;
    memcpy(&size, p, sizeof(size));
    p += sizeof(size);
    memcpy(&mtime, p, sizeof(mtime));
    p += sizeof(mtime);
    memcpy(&offset, p, sizeof(offset));
    p += sizeof(offset);

    if (offset >= 0 && (uint64_t)offset + sizeof(int) <= size) {
      uint64_t remain = size - (uint64_t)offset;
      if (remain < min_remain) min_remain = remain;
      readable_files++;
    }
  }

  if (header.method == REOMP_ENV_METHOD_TID) {
    if (readable_files < 1) {
      REOMP_CKPT_SET_REASON("tid checkpoint at/near EOF");
      return 0;
    }
  } else {
    if (readable_files != header.num_files) {
      REOMP_CKPT_SET_REASON("clock checkpoint has EOF thread files: readable=%u total=%u",
                            readable_files,
                            header.num_files);
      return 0;
    }
  }

  if (min_remaining_bytes != NULL) {
    *min_remaining_bytes = (min_remain == (uint64_t)-1)? 0:min_remain;
  }

  REOMP_CKPT_SET_REASON("ok");
  return 1;

#undef REOMP_CKPT_SET_REASON
}

static int reomp_ckpt_select_latest_path(char *out_path, size_t out_path_len)
{
  typedef struct {
    std::string path;
    time_t mtime;
  } reomp_ckpt_candidate_t;

  DIR *dir;
  struct dirent *entry;
  std::vector<reomp_ckpt_candidate_t> candidates;

  dir = opendir(reomp_config.replay_ckpt_dir);
  if (dir == NULL) return -1;

  while ((entry = readdir(dir)) != NULL) {
    size_t len = strlen(entry->d_name);
    struct stat sb;
    char full[PATH_MAX];

    if (len < 7) continue;
    if (strcmp(&entry->d_name[len - 7], ".ckpt.A") != 0 &&
        strcmp(&entry->d_name[len - 7], ".ckpt.B") != 0) {
      continue;
    }

    snprintf(full, sizeof(full), "%s/%s", reomp_config.replay_ckpt_dir, entry->d_name);
    if (stat(full, &sb) != 0) continue;

    reomp_ckpt_candidate_t c;
    c.path = full;
    c.mtime = sb.st_mtime;
    candidates.push_back(c);
  }

  closedir(dir);
  if (candidates.empty()) return -1;

  std::sort(candidates.begin(), candidates.end(),
            [](const reomp_ckpt_candidate_t &a, const reomp_ckpt_candidate_t &b) {
              return a.mtime > b.mtime;
            });

  size_t best_index = (size_t)-1;
  uint64_t best_min_remain = 0;
  time_t best_mtime = 0;

  for (size_t i = 0; i < candidates.size(); i++) {
    std::vector<uint8_t> blob;
    char reason[256];
    uint64_t min_remain = 0;
    if (reomp_ckpt_read_file(candidates[i].path.c_str(), blob) != 0) continue;
    if (reomp_ckpt_blob_is_restartable(blob, &min_remain, reason, sizeof(reason))) {
      if (min_remain < g_ckpt_min_remaining_bytes) {
        MUTIL_PRT("ReOMP checkpoint latest skipped: %s (min_remaining_bytes=%llu < threshold=%llu)",
                  candidates[i].path.c_str(),
                  (unsigned long long)min_remain,
                  (unsigned long long)g_ckpt_min_remaining_bytes);
        continue;
      }
      if (best_index == (size_t)-1 ||
          min_remain > best_min_remain ||
          (min_remain == best_min_remain && candidates[i].mtime > best_mtime)) {
        best_index = i;
        best_min_remain = min_remain;
        best_mtime = candidates[i].mtime;
      }
    } else {
      MUTIL_PRT("ReOMP checkpoint latest skipped: %s (%s)", candidates[i].path.c_str(), reason);
    }
  }

  if (best_index != (size_t)-1) {
    MUTIL_PRT("ReOMP checkpoint latest selected: %s (min_remaining_bytes=%llu)",
              candidates[best_index].path.c_str(),
              (unsigned long long)best_min_remain);
    snprintf(out_path, out_path_len, "%s", candidates[best_index].path.c_str());
    return 0;
  }

  MUTIL_PRT("ReOMP checkpoint latest: no candidate met threshold=%llu, fallback to newest file",
            (unsigned long long)g_ckpt_min_remaining_bytes);

  snprintf(out_path, out_path_len, "%s", candidates[0].path.c_str());
  return 0;
}

static int reomp_ckpt_parse_and_restore(const std::vector<uint8_t> &blob)
{
  const uint8_t *p;
  const uint8_t *end;
  reomp_ckpt_header_t header;
  uint64_t checksum_expected;
  uint64_t checksum_actual;
  std::vector<reomp_ckpt_file_state_t> files;

  if (blob.size() < sizeof(reomp_ckpt_header_t) + sizeof(uint64_t)) return -1;

  memcpy(&checksum_expected, &blob[blob.size() - sizeof(uint64_t)], sizeof(uint64_t));
  checksum_actual = reomp_ckpt_checksum(&blob[0], blob.size() - sizeof(uint64_t));
  if (checksum_expected != checksum_actual) {
    return -1;
  }

  memcpy(&header, &blob[0], sizeof(header));
  if (header.magic != REOMP_CKPT_MAGIC || header.schema_version != REOMP_CKPT_SCHEMA_VERSION) return -1;
  if ((int)header.mode != REOMP_ENV_MODE_REPLAY) {
    MUTIL_ERR("restore failed: checkpoint mode=%u is not replay", header.mode);
  }
  if ((int)header.method != reomp_config.method) {
    MUTIL_ERR("restore failed: checkpoint method mismatch: ckpt=%u runtime=%d", header.method, reomp_config.method);
  }
  if ((int)header.rank != reomp_ckpt_get_rank()) {
    MUTIL_ERR("restore failed: rank mismatch: ckpt=%d runtime=%d", (int)header.rank, reomp_ckpt_get_rank());
  }
  if ((int)header.omp_num_threads != omp_get_max_threads()) {
    MUTIL_ERR("restore failed: omp thread mismatch: ckpt=%u runtime=%d", header.omp_num_threads, omp_get_max_threads());
  }
  if ((size_t)header.num_locks != reomp_ckpt_get_num_locks()) {
    MUTIL_ERR("restore failed: num_locks mismatch: ckpt=%u runtime=%zu", header.num_locks, reomp_ckpt_get_num_locks());
  }
  if ((int)header.endianness != reomp_ckpt_is_little_endian() ||
      (int)header.sizeof_int != (int)sizeof(int) ||
      (int)header.sizeof_size_t != (int)sizeof(size_t)) {
    MUTIL_ERR("restore failed: ABI/endianness mismatch");
  }

  p = &blob[sizeof(reomp_ckpt_header_t)];
  end = &blob[blob.size() - sizeof(uint64_t)];

  files.clear();
  for (uint32_t i = 0; i < header.num_files; i++) {
    reomp_ckpt_file_state_t fs;
    uint32_t path_len;

    if (p + sizeof(path_len) > end) return -1;
    memcpy(&path_len, p, sizeof(path_len));
    p += sizeof(path_len);

    if (path_len == 0 || path_len >= PATH_MAX) return -1;
    if (p + path_len + sizeof(fs.size) + sizeof(fs.mtime) + sizeof(fs.offset) > end) return -1;

    memset(&fs, 0, sizeof(fs));
    memcpy(fs.path, p, path_len);
    fs.path[path_len] = '\0';
    p += path_len;

    memcpy(&fs.size, p, sizeof(fs.size));
    p += sizeof(fs.size);
    memcpy(&fs.mtime, p, sizeof(fs.mtime));
    p += sizeof(fs.mtime);
    memcpy(&fs.offset, p, sizeof(fs.offset));
    p += sizeof(fs.offset);

    files.push_back(fs);
  }

  reomp_ckpt_validate_file_identity_or_die(files);

  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    int replay_thread_num;
    int current_tid;
    int nest_num;
    if (p + sizeof(int) * 3 > end) return -1;
    memcpy(&replay_thread_num, p, sizeof(int)); p += sizeof(int);
    memcpy(&current_tid, p, sizeof(int)); p += sizeof(int);
    memcpy(&nest_num, p, sizeof(int)); p += sizeof(int);

    if (reomp_ckpt_restore_offsets(files) != 0) {
      MUTIL_ERR("restore failed: unable to restore record file offset");
    }
    reomp_gate_tid_import_state(replay_thread_num, current_tid, nest_num, (long)files[0].offset);
  } else {
    std::vector<int> nest_nums;
    std::vector<int> current_clocks;
    std::vector<int> scheduling_clocks;
    int current_tid;

    nest_nums.resize(header.omp_num_threads);
    current_clocks.resize(header.num_locks);
    scheduling_clocks.resize(header.num_locks);

    if (p + sizeof(int) > end) return -1;
    memcpy(&current_tid, p, sizeof(int));
    p += sizeof(int);

    if (p + sizeof(int) * nest_nums.size() > end) return -1;
    memcpy(&nest_nums[0], p, sizeof(int) * nest_nums.size());
    p += sizeof(int) * nest_nums.size();

    if (p + sizeof(int) * current_clocks.size() > end) return -1;
    memcpy(&current_clocks[0], p, sizeof(int) * current_clocks.size());
    p += sizeof(int) * current_clocks.size();

    if (p + sizeof(int) * scheduling_clocks.size() > end) return -1;
    memcpy(&scheduling_clocks[0], p, sizeof(int) * scheduling_clocks.size());
    p += sizeof(int) * scheduling_clocks.size();

    if (reomp_ckpt_restore_offsets(files) != 0) {
      MUTIL_ERR("restore failed: unable to restore record file offsets");
    }

    reomp_gate_clock_import_state(current_tid,
                                  &nest_nums[0],
                                  &current_clocks[0],
                                  &scheduling_clocks[0],
                                  nest_nums.size(),
                                  current_clocks.size());
  }

  return 0;
}

void reomp_replay_ckpt_maybe_restore()
{
  char path[PATH_MAX];
  std::vector<uint8_t> blob;
  int mpi_flag = 0;

  if (!g_ckpt_initialized || g_ckpt_restore_attempted) return;
  if (!reomp_config.replay_ckpt_enable) return;
  if (reomp_config.mode != REOMP_ENV_MODE_REPLAY) return;

  if (reomp_config.method == REOMP_ENV_METHOD_TID) {
    MPI_Initialized(&mpi_flag);
    if (!mpi_flag) return;
  }

  g_ckpt_restore_attempted = 1;

  if (strcmp(reomp_config.replay_restore_from, "latest") == 0) {
    if (reomp_ckpt_select_latest_path(path, sizeof(path)) != 0) {
      MUTIL_PRT("ReOMP checkpoint restore: no checkpoint found, start from beginning");
      return;
    }
  } else {
    snprintf(path, sizeof(path), "%s", reomp_config.replay_restore_from);
    if (access(path, F_OK) != 0) {
      MUTIL_ERR("restore failed: checkpoint file does not exist: %s", path);
    }
  }

  if (reomp_ckpt_read_file(path, blob) != 0) {
    MUTIL_ERR("restore failed: unable to read checkpoint file: %s", path);
  }

  if (reomp_ckpt_parse_and_restore(blob) != 0) {
    MUTIL_ERR("restore failed: checkpoint parse/validation failed: %s", path);
  }

  MUTIL_PRT("ReOMP checkpoint restored from: %s", path);
}

void reomp_replay_ckpt_init()
{
  const char *env;

  if (g_ckpt_initialized) return;
  g_ckpt_initialized = 1;
  g_ckpt_restore_attempted = 0;
  g_ckpt_pending = 0;
  g_ckpt_event_count = 0;
  g_ckpt_next_slot_a = 1;

  env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_MIN_REMAINING);
  if (env != NULL) {
    unsigned long long v = strtoull(env, NULL, 10);
    if (v > 0ULL) g_ckpt_min_remaining_bytes = (uint64_t)v;
  }

  omp_init_lock(&g_ckpt_lock);
  reomp_replay_ckpt_maybe_restore();
}

void reomp_replay_ckpt_finalize()
{
  if (!g_ckpt_initialized) return;
  omp_destroy_lock(&g_ckpt_lock);
  g_ckpt_initialized = 0;
}

void reomp_replay_ckpt_request()
{
  if (!g_ckpt_initialized || !reomp_config.replay_ckpt_enable) return;
  g_ckpt_pending = 1;
}

void reomp_replay_ckpt_on_control(int control)
{
  if (!g_ckpt_initialized || !reomp_config.replay_ckpt_enable) return;
  if (reomp_config.mode != REOMP_ENV_MODE_REPLAY) return;

  reomp_replay_ckpt_maybe_restore();

  if (reomp_ckpt_should_count_event(control) && reomp_config.replay_ckpt_event_interval > 0) {
    g_ckpt_event_count++;
    if (g_ckpt_event_count % (uint64_t)reomp_config.replay_ckpt_event_interval == 0ULL) {
      g_ckpt_pending = 1;
    }
  }

  if (!g_ckpt_pending) return;
  if (!reomp_ckpt_is_safe_control(control)) return;

  if (omp_get_thread_num() != 0) return;

  omp_set_lock(&g_ckpt_lock);
  if (g_ckpt_pending) {
    reomp_ckpt_save_now();
    g_ckpt_pending = 0;
  }
  omp_unset_lock(&g_ckpt_lock);
}
