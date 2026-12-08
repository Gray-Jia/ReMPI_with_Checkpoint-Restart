#include "rempi_cr.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <mpi.h>

#include "rempi_config.h"
#include "rempi_err.h"
#include "rempi_re.h"

extern rempi_re *rempi_record_replay;
thread_local bool rempi_internal_thread = false;

void rempi_cr_exclude_thread()
{
  rempi_internal_thread = true;
}

namespace {
bool enabled = false;
bool restart_pending = false;
std::string checkpoint_directory;
std::string run_id;

struct checkpoint_state {
  uint64_t magic;
  uint64_t log_size;
  uint64_t log_hash;
  uint64_t validation_code;
  rempi_replay_cursor position;
  uint32_t version;
  uint32_t mode;
  uint32_t rank;
  uint32_t ranks;
  uint32_t gzip;
};

const uint64_t checkpoint_magic = UINT64_C(0x52454d5049435201);
const size_t sample_size = 4096;

bool flag(const char *name)
{
  const char *value = getenv(name);
  return value && strcmp(value, "1") == 0;
}

bool valid_component(const char *value)
{
  return value && *value &&
      strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") ==
          strlen(value);
}

bool all_ranks(bool local)
{
  int value = local, result = 0;
  return PMPI_Allreduce(&value, &result, 1, MPI_INT, MPI_MIN, MPI_COMM_WORLD) == MPI_SUCCESS
      && result != 0;
}

std::string checkpoint_prefix(const char *name, int version)
{
  // Length prefixes distinguish run IDs and names containing separators.
  return checkpoint_directory + "/rempi-" + std::to_string(run_id.size()) + "-" + run_id +
      "-" + std::to_string(strlen(name)) + "-" + name + "-" +
      std::to_string(rempi_mode) + "-v" + std::to_string(version);
}

std::string rank_log(int rank)
{
  return rempi_record_dir_path + "/rank_" + std::to_string(rank) + ".rempi";
}

bool read_at(int fd, void *data, size_t size, off_t offset)
{
  char *next = static_cast<char *>(data);
  while (size != 0) {
    const ssize_t count = pread(fd, next, size, offset);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) return false;
    next += count;
    offset += count;
    size -= count;
  }
  return true;
}

bool log_fingerprint(int rank, uint64_t &length, uint64_t &hash, bool capture)
{
  const int fd = open(rank_log(rank).c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat info;
  bool ok = fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0;
  if (ok) {
    const auto actual = static_cast<uint64_t>(info.st_size);
    if (capture && rempi_mode == REMPI_ENV_REMPI_MODE_REPLAY) length = actual;
    ok = actual >= length && (rempi_mode != REMPI_ENV_REMPI_MODE_REPLAY || actual == length);
  }
  if (ok) {
    // Sample both ends of just the checkpointed prefix in record mode.
    unsigned char data[sample_size];
    uint64_t computed = UINT64_C(14695981039346656037);
    const size_t count = length < sample_size ? length : sample_size;
    ok = read_at(fd, data, count, 0);
    if (ok) {
      for (size_t i = 0; i < count; ++i) computed = (computed ^ data[i]) * UINT64_C(1099511628211);
    }
    if (ok && length > count) {
      ok = read_at(fd, data, count, static_cast<off_t>(length - count));
      if (ok) {
        for (size_t i = 0; i < count; ++i) computed = (computed ^ data[i]) * UINT64_C(1099511628211);
      }
    }
    if (capture) hash = computed;
    else ok = ok && hash == computed;
  }
  close(fd);
  return ok;
}

bool sync_fd(int fd)
{
  int result;
  do {
    result = fsync(fd);
  } while (result < 0 && errno == EINTR);
  return result == 0;
}

bool sync_directory()
{
  const int fd = open(checkpoint_directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return false;
  const bool ok = sync_fd(fd);
  close(fd);
  return ok;
}

bool publish(const std::string &path, const void *data, size_t size)
{
  std::string temporary = path + ".tmp.XXXXXX";
  int fd = mkstemp(&temporary[0]);
  if (fd < 0) return false;
  const char *next = static_cast<const char *>(data);
  while (size != 0) {
    const ssize_t count = write(fd, next, size);
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) break;
    next += count;
    size -= count;
  }
  const bool synced = size == 0 && sync_fd(fd);
  const bool closed = close(fd) == 0;
  if (synced && closed && rename(temporary.c_str(), path.c_str()) == 0) {
    if (sync_directory()) return true;
    unlink(path.c_str());
    return false;
  }
  unlink(temporary.c_str());
  return false;
}

bool load(const char *name, int version, checkpoint_state &state, bool verify_log)
{
  if (!valid_component(name) || version <= 0) return false;
  int rank, ranks;
  PMPI_Comm_rank(MPI_COMM_WORLD, &rank);
  PMPI_Comm_size(MPI_COMM_WORLD, &ranks);
  const std::string prefix = checkpoint_prefix(name, version);
  if (access((prefix + ".ready").c_str(), F_OK) != 0) return false;
  const std::string path = prefix + "-rank_" + std::to_string(rank) + ".ckpt";
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat info;
  const bool complete = fstat(fd, &info) == 0 && info.st_size == sizeof(state) &&
      read_at(fd, &state, sizeof(state), 0);
  close(fd);
  if (!complete || state.magic != checkpoint_magic || state.version != static_cast<uint32_t>(version) ||
      state.mode != static_cast<uint32_t>(rempi_mode) || state.gzip != static_cast<uint32_t>(rempi_gzip) ||
      state.rank != static_cast<uint32_t>(rank) || state.ranks != static_cast<uint32_t>(ranks) ||
      state.position.chunk_offset > state.log_size ||
      state.validation_code > std::numeric_limits<size_t>::max()) {
    return false;
  }
  if (rempi_mode == REMPI_ENV_REMPI_MODE_RECORD &&
      (state.position.chunk_offset != state.log_size || state.position.event_index || state.position.repetitions)) {
    return false;
  }
  return !verify_log || log_fingerprint(rank, state.log_size, state.log_hash, false);
}
} // namespace

void rempi_cr_configure()
{
  enabled = flag("REMPI_CR_ENABLE");
  restart_pending = flag("REMPI_CR_RESTART");
  if (restart_pending && !enabled) {
    REMPI_ERR("REMPI_CR_RESTART=1 requires REMPI_CR_ENABLE=1");
  }
  if (!enabled) return;
  if (!rempi_lite || rempi_encode != REMPI_ENV_REMPI_ENCODE_BASIC || rempi_gzip) {
    REMPI_ERR("ReMPI checkpoint/restart requires BASIC encoding without gzip");
  }
  const char *directory = getenv("REMPI_CR_DIR");
  checkpoint_directory = directory && *directory ? directory : rempi_record_dir_path;
  const char *id = getenv("REMPI_CR_RUN_ID");
  if (!valid_component(id)) {
    REMPI_ERR("Set REMPI_CR_RUN_ID to a nonempty identifier for this run");
  }
  run_id = id;
  if (!restart_pending && mkdir(checkpoint_directory.c_str(), S_IRWXU) != 0 && errno != EEXIST) {
    REMPI_ERR("Cannot create checkpoint directory %s: %s", checkpoint_directory.c_str(), strerror(errno));
  }
}

int rempi_cr_enabled()
{
  return enabled && rempi_record_replay;
}

bool rempi_cr_restart_pending()
{
  return restart_pending;
}

int rempi_checkpoint_available(const char *name, int version)
{
  checkpoint_state state = {};
  return rempi_cr_enabled() && load(name, version, state, restart_pending);
}

int rempi_checkpoint(const char *name, int version)
{
  if (!rempi_cr_enabled()) return 0;
  if (!all_ranks(valid_component(name) && version > 0 && !restart_pending)) return -1;
  const std::string prefix = checkpoint_prefix(name, version);
  const std::string marker = prefix + ".ready";
  if (!all_ranks(access(marker.c_str(), F_OK) != 0)) return -1;
  int rank, ranks;
  PMPI_Comm_rank(MPI_COMM_WORLD, &rank);
  PMPI_Comm_size(MPI_COMM_WORLD, &ranks);
  checkpoint_state state = {};
  state.magic = checkpoint_magic;
  state.version = version;
  state.mode = rempi_mode;
  state.rank = rank;
  state.ranks = ranks;
  state.gzip = rempi_gzip;
  bool ok = rempi_record_replay->checkpoint_recorder()->checkpoint_position(
      state.position, state.validation_code);
  if (!ok) {
    REMPI_ALT("Checkpoint %s/%d requires a running ReMPI recorder and completed MPI requests", name, version);
  } else {
    state.log_size = state.position.chunk_offset;
    ok = log_fingerprint(rank, state.log_size, state.log_hash, true);
  }
  if (!all_ranks(ok)) return -1;
  const std::string file = prefix + "-rank_" + std::to_string(rank) + ".ckpt";
  if (!all_ranks(publish(file, &state, sizeof(state)))) return -1;
  return all_ranks(rank != 0 || publish(marker, &checkpoint_magic, sizeof(checkpoint_magic))) ? 0 : -1;
}

int rempi_restart(const char *name, int version)
{
  if (!rempi_cr_enabled()) return 0;
  checkpoint_state state = {};
  const bool ready = restart_pending && load(name, version, state, true);
  if (!ready) {
    REMPI_ALT("Cannot restore ReMPI checkpoint %s/%d; check the run ID, mode, log and REMPI_CR_RESTART",
              name ? name : "", version);
  }
  if (!all_ranks(ready)) return -1;
  const bool restored = rempi_record_replay->checkpoint_recorder()->restore_position(
      state.position, state.validation_code);
  if (!all_ranks(restored)) return -1;
  restart_pending = false;
  REMPI_ALT("Restored ReMPI checkpoint %s/%d at log block offset %llu, event %u, repetitions %u",
            name, version, static_cast<unsigned long long>(state.position.chunk_offset),
            state.position.event_index, state.position.repetitions);
  return 0;
}
