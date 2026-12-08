#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h> 
#include <fcntl.h>
#include <omp.h>
#include <mpi.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <linux/limits.h>

#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <atomic>
#include <list>

#include "reomp.h"
#include "reomp_config.h"
#include "reomp_record_cr.h"
#include "reomp_gate.h"
#include "reomp_mem.h"
#include "reomp_mon.h"
#include "mutil.h"

#define REOMP_WITH_LOCK (1)
#define REOMP_WITHOUT_LOCK (2)

static void reomp_tgate_init(int control, size_t num_locks);
static void reomp_tgate_finalize();
static void reomp_tgate_in(int control, void* ptr, size_t lock_id, int lock);
static void reomp_tgate_out(int control, void* ptr, size_t lock_id, int lock);
static void reomp_tgate_in_bef_reduce_begin(int control, void* ptr, size_t null);
static void reomp_tgate_in_aft_reduce_begin(int control, void* ptr, size_t reduction_method);
static void reomp_tgate_out_reduce_end(int control, void* ptr, size_t reduction_method);
static void reomp_tgate_out_bef_reduce_end(int control, void* ptr, size_t reduction_method);
static void reomp_tgate_out_aft_reduce_end(int control, void* ptr, size_t reduction_method);


static FILE *fp = NULL;
static bool reset_record_file_on_write = false;
static FILE* fds[REOMP_MAX_THREAD];


static int reomp_mode = -1;
static int replay_thread_num = -1;


static omp_lock_t file_read_mutex_lock;
static omp_nest_lock_t file_write_mutex_lock; // old
static omp_lock_t *record_locks = NULL; // new
static omp_lock_t reomp_omp_tid_umap_mutex_lock; // not used
static int critical_flag = 0;
static int reomp_omp_call_depth;
static unordered_map<int64_t, int> reomp_omp_tid_umap;
static char* record_file_dir = "/tmp";
static char record_file_path[256];

static int time_tid = 0;

static vector<list<char*>*> callstack;
static vector<size_t> callstack_hash;
static unordered_map<size_t, size_t> callstack_hash_umap;
static int is_callstack_init = 0;

static volatile int current_tid = -1;
static volatile int nest_num = 0;
static size_t reomp_tgate_num_locks = 0;


reomp_gate_t reomp_gate_tid = {
  reomp_tgate_init,
  reomp_tgate_finalize,
  reomp_tgate_in,
  reomp_tgate_out,
  reomp_tgate_in_bef_reduce_begin,
  reomp_tgate_in_aft_reduce_begin,
  reomp_tgate_out_bef_reduce_end,
  reomp_tgate_out_aft_reduce_end,
};

static int reomp_tgate_get_thread_num()
{
  return omp_get_thread_num();
}

static void reomp_tgate_init_file(int control)
{
  int my_rank;
  struct stat st;

  if (control == REOMP_BEF_MAIN) {
    sprintf(record_file_path, "%s/rank_x.reomp", reomp_config.record_dir);
  } else if (control == REOMP_AFT_MPI_INIT) {
    if (fp == NULL) return;
    MPI_Comm_rank(MPI_COMM_WORLD, &my_rank);
    reomp_util_init(my_rank);
    fclose(fp);
    sprintf(record_file_path, "%s/rank_%d.reomp", reomp_config.record_dir, my_rank);
  } else {
    MUTIL_DBG("No such control: %d", control);
  }
  int flags = -1;
  int mode = -1;
  char *fmode;

  if (reomp_config.mode == REOMP_ENV_MODE_RECORD) {
    if (reomp_config.record_ckpt_enable) {
      flags = O_RDWR;
      mode  = 0;
      fmode = (char*)"r+";
    } else {
      flags = O_CREAT | O_WRONLY;
      mode  = S_IRUSR | S_IWUSR;
      fmode = (char*)"w+";
    }
  } else {
    flags = O_RDONLY;
    mode  = 0;
    fmode = (char*)"r";
    omp_init_lock(&file_read_mutex_lock);
  }

  reset_record_file_on_write = reomp_config.mode == REOMP_ENV_MODE_RECORD
      && reomp_config.record_ckpt_enable && !reomp_record_cr_is_restore();
  fp = fopen(record_file_path, fmode);
  if (fp == NULL && reset_record_file_on_write && errno == ENOENT) {
    fp = fopen(record_file_path, "w+");
  }
  if (fp == NULL) {
    MUTIL_ERR("file fopen failed: errno=%d path=%s flags=%d moe=%d (%d %d)", 
	      errno, record_file_path, flags, mode, O_CREAT | O_WRONLY, O_WRONLY);
  }

  return;
}

// TID opens its stream before the application has selected a checkpoint to restore.
static void reomp_tgate_reset_record_file()
{
  if (!reset_record_file_on_write) return;
  if (ftruncate(fileno(fp), 0) != 0) {
    MUTIL_ERR("Failed to truncate the TID record file: %s", record_file_path);
  }
  reset_record_file_on_write = false;
}

static size_t reomp_tgate_write_tid(int tid)
{
  if (!reomp_config.record_ckpt_enable) {
    return fwrite(&tid, sizeof(int), 1, fp);
  }
  flockfile(fp);
  reomp_tgate_reset_record_file();
  size_t written = fwrite_unlocked(&tid, sizeof(int), 1, fp);
  funlockfile(fp);
  return written;
}

static void reomp_tgate_finalize_file()
{
  double entire_time = 0, gate_time = 0, io_time = 0;

  //  tmp_time = reomp_util_get_time();
  MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_IO_TIME, NULL);
  reomp_tgate_reset_record_file();
  fsync(fileno(fp));
  fclose(fp);
  //io_time += reomp_util_get_time() - tmp_time;
  MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_IO_TIME, NULL);

  MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_ENTIRE, NULL);
  MUTIL_TIMER(MUTIL_TIMER_GET_TIME, REOMP_TIMER_ENTIRE, &entire_time);
  MUTIL_TIMER(MUTIL_TIMER_GET_TIME, REOMP_TIMER_GATE_TIME, &gate_time);
  MUTIL_TIMER(MUTIL_TIMER_GET_TIME, REOMP_TIMER_IO_TIME, &io_time);
  MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_ENTIRE, NULL);
  MUTIL_DBG("Overhead: %f (Gate: %f, IO: %f) VERSION: %d", entire_time, gate_time, io_time, REOMP_RR_VERSION);

  REOMP_MON_SAMPLE_CALLSTACK_PRINT();

  return;
}


static void reomp_tgate_init_locks(size_t num_locks)
{
  reomp_tgate_num_locks = num_locks;
  if (record_locks != NULL) return;
  MUTIL_DBG("###reomp_tgate_init_locks-->num_locks:%zu",num_locks);
  record_locks = (omp_lock_t*)malloc(sizeof(omp_lock_t) * num_locks);
  for (int i = 0; i < num_locks; i++) {
    omp_init_lock(&record_locks[i]);
  }
  return;
}




static void reomp_tgate_init(int control, size_t num_locks)
{
  reomp_tgate_init_file(control);
  reomp_tgate_init_locks(num_locks);
  omp_init_lock(&reomp_omp_tid_umap_mutex_lock);
  return;
}

static void reomp_tgate_finalize()
{
  reomp_tgate_finalize_file();
  return;
}

size_t reomp_gate_tid_get_num_locks()
{
  return reomp_tgate_num_locks;
}

int reomp_gate_tid_get_current_tid()
{
  return current_tid;
}

int reomp_gate_tid_get_nest_num()
{
  return nest_num;
}

int reomp_gate_tid_get_replay_thread_num()
{
  return replay_thread_num;
}

int reomp_gate_tid_set_shared_offset(long offset)
{
  if (fp == NULL) return -1;
  if (fseek(fp, offset, SEEK_SET) != 0) return -1;
  return 0;
}

long reomp_gate_tid_get_shared_offset()
{
  if (fp == NULL) return -1;
  return ftell(fp);
}

int reomp_gate_tid_get_record_path(char *buf, size_t buf_len)
{
  if (buf == NULL || buf_len == 0) return -1;
  snprintf(buf, buf_len, "%s", record_file_path);
  return 0;
}

void reomp_gate_tid_import_state(int replay_thread_num_in,
                                 int current_tid_in,
                                 int nest_num_in,
                                 long shared_offset)
{
  replay_thread_num = replay_thread_num_in;
  current_tid = current_tid_in;
  nest_num = nest_num_in;
  if (shared_offset >= 0) {
    reomp_gate_tid_set_shared_offset(shared_offset);
  }
}



static void reomp_tgate_in(int control, void* ptr, size_t lock_id, int lock)
{
  int tid;
  size_t ret;
  //MUTIL_DBG("==0==reomp_tgate_in-mode1");
  tid = reomp_tgate_get_thread_num();
  //MUTIL_DBG("===0===reomp_tgate_in: control: %d,tid: %d,current_tid: %d,lock_id: %zu",control,tid,current_tid,lock_id);
  if (tid == current_tid) {
    nest_num++;
    //MUTIL_DBG("===0-1===reomp_tgate_in: control: %d,tid: %d,current_tid: %d,lock_id: %zu,nest_num: %d",control,tid,current_tid,lock_id,nest_num);
    return;
  }
  
  if (reomp_config.mode == REOMP_ENV_MODE_RECORD) {

    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_GATE_TIME, NULL);
    //if(lock == REOMP_WITH_LOCK) omp_set_nest_lock(&record_locks[lock_id]);
   int isLockReleased=omp_test_lock(&record_locks[lock_id]);
   //MUTIL_DBG("S###==1==reomp_tgate_in: control: %d,tid: %d,lock_id: %zu,isLockReleased: %d", control,tid, lock_id,isLockReleased);
   if (isLockReleased) {
    omp_unset_lock(&record_locks[lock_id]);
   }
    omp_set_lock(&record_locks[lock_id]);
   //MUTIL_DBG("###==1==reomp_tgate_in: control: %d,tid: %d ,lock_id: %zu,isLockReleased: %d ###E", control, tid, lock_id,isLockReleased);

    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_GATE_TIME, NULL);
  } 
  else {    
    //MUTIL_DBG("==1==reomp_tgate_in-mode1");
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_GATE_TIME, NULL);
    while (tid != replay_thread_num) {
      if(omp_test_lock(&file_read_mutex_lock) != 0) {
	if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_GATE_TIME, NULL);
	if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_IO_TIME, NULL);
	ret = fread(&replay_thread_num, sizeof(int), 1, fp);
	if (feof(fp)) MUTIL_ERR("fread reached the end of record file");
	if (ferror(fp))  MUTIL_ERR("fread failed");
	if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_IO_TIME, NULL);
	if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_GATE_TIME, NULL);
      }
    }
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_GATE_TIME, NULL);
    //MUTIL_DBG("==2==reomp_tgate_in-mode1");
  }
#ifdef ENABLE_MEM_SYNC
  __sync_synchronize();
#endif
  current_tid = tid;
  //MUTIL_DBG("===2===reomp_tgate_in: control: %d,tid: %d,current_tid: %d,nest_num: %d",control,tid,current_tid,nest_num);
  //  MUTIL_DBG("Gate-In: tid: %d: lock: %d, replay_thread_num: %d", tid, lock, replay_thread_num);
  //reomp_util_btrace();
  return;
}


static void reomp_tgate_out(int control, void* ptr, size_t lock_id, int lock)
{
  int tid;
  size_t ret;
  tid = reomp_tgate_get_thread_num();
  //MUTIL_DBG("==0==reomp_tgate_out-mode1");
  //MUTIL_DBG("===0===reomp_tgate_out: control: %d,tid: %d,current_tid: %d,lock_id: %zu,nest_num: %d",control,tid,current_tid,lock_id,nest_num); 
  if (nest_num) {
    nest_num--;
    //MUTIL_DBG("==1-0==:reomp_tgate_out_nest_num: control: %d,tid: %d,current_tid: %d,lock_id: %zu,nest_num: %d", control,tid ,current_tid,lock_id,nest_num);
    return;
  }
  //MUTIL_DBG("==1==reomp_tgate_out: control: %d,tid: %d,current_tid: %d,lock_id: %zu", control,tid,current_tid ,lock_id);
  current_tid = -1;

#ifdef ENABLE_MEM_SYNC
  __sync_synchronize();
#endif

  //tid = reomp_tgate_get_thread_num();
  if (reomp_config.mode == REOMP_ENV_MODE_RECORD) {
#ifndef REOMP_SKIP_RECORD
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_IO_TIME, NULL);
    ret = reomp_tgate_write_tid(tid);
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_IO_TIME, NULL);
    if (ret != 1) MUTIL_ERR("fwrite failed");
#endif

    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_GATE_TIME, NULL);
    
    //MUTIL_DBG("S==2==reomp_tgate_out_unset: control:%d,tid: %d,current_tid: %d,lock_id: %zu", control, tid,current_tid ,lock_id);
    omp_unset_lock(&record_locks[lock_id]);
    //MUTIL_DBG("==2==reomp_tgate_out_unset: control:%d,tid: %d,current_tid: %d,lock_id: %zu!!!E", control, tid,current_tid, lock_id);
    
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_GATE_TIME, NULL);
    
  } 
  else {
    //    MUTIL_DBG("tid: %d: end: %d (unlock: %d)", tid, replay_thread_num, lock);
    //    fprintf(stderr, "%d\n", tid);
    //    MUTIL_DBGI(1, "tid: %d", tid);
    //    if (tid != replay_thread_num) {
      //      MUTIL_ERR("tid: %d: end: %d", tid, replay_thread_num);
    //    }
  
    replay_thread_num = -1;
    //    pthread_mutex_unlock(&file_read_mutex);
    //    if (tid == time_tid) tmp_time = reomp_util_get_time();
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_START, REOMP_TIMER_GATE_TIME, NULL);
    //MUTIL_DBG("==1==reomp_tgate_out-mode1- > control: %d,tid: %d,current_tid: %d,lock_id: %zu", control, tid, current_tid, lock_id);
    omp_unset_lock(&file_read_mutex_lock);
    //MUTIL_DBG("==2==reomp_tgate_out-mode1- > control: %d,tid: %d,current_tid: %d,lock_id: %zu", control, tid, current_tid, lock_id);
    //    if (tid == time_tid) lock_time += reomp_util_get_time() - tmp_time;
    if (tid == time_tid) MUTIL_TIMER(MUTIL_TIMER_STOP, REOMP_TIMER_GATE_TIME, NULL);
    
  }
  return;
}


static  void reomp_tgate_in_bef_reduce_begin(int control, void* ptr, size_t null)
{
  return;
}

static  void reomp_tgate_in_aft_reduce_begin(int control, void* ptr, size_t reduction_method)
{
  return;
}

static  void reomp_tgate_out_bef_reduce_end(int control, void* ptr, size_t reduction_method)
{
  return;
}

static  void reomp_tgate_out_aft_reduce_end(int control, void* ptr, size_t reduction_method)
{
  return;
}

extern "C" void reomp_gate_tid_export_state_for_cr(
  int* out_current_tid,
  int* out_nest_num,
  int* out_replay_thread_num)
{
  if (out_current_tid != NULL) {
    *out_current_tid = current_tid;
  }
  if (out_nest_num != NULL) {
    *out_nest_num = nest_num;
  }
  if (out_replay_thread_num != NULL) {
    *out_replay_thread_num = replay_thread_num;
  }
}

extern "C" void reomp_gate_tid_import_state_for_cr(
  int in_current_tid,
  int in_nest_num,
  int in_replay_thread_num)
{
  current_tid = in_current_tid;
  nest_num = in_nest_num;
  replay_thread_num = in_replay_thread_num;
}

extern "C" long reomp_gate_tid_get_offset_for_cr()
{
  if (fp == NULL) return -1;
  return ftell(fp);
}

extern "C" int reomp_gate_tid_set_offset_for_cr(long offset)
{
  if (fp == NULL) {
    fp = fopen(record_file_path, reomp_config.mode == REOMP_ENV_MODE_RECORD ? "r+" : "r");
    if (fp == NULL) return -1;
  }
  if (fseek(fp, offset, SEEK_SET) != 0) return -1;
  reset_record_file_on_write = false;
  return 0;
}



extern "C" void reomp_gate_tid_flush_for_cr()
{
  if (fp != NULL) {
    reomp_tgate_reset_record_file();
    fflush(fp);
    fsync(fileno(fp));
  }
}
