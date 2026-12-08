#ifndef REOMP_CONFIG_H_
#define REOMP_CONFIG_H_

#include <stddef.h>

#define REOMP_MAX_THREAD (256)

#define REOMP_TIMER_MAIN       (0)
#define REOMP_TIMER_ENTIRE     (1)
#define REOMP_TIMER_GATE_TIME  (2)
#define REOMP_TIMER_IO_TIME    (3)

#define REOMP_ENV_NAME_MODE   "REOMP_MODE"
#define REOMP_ENV_MODE_RECORD (0)
#define REOMP_ENV_MODE_REPLAY (1)
#define REOMP_ENV_MODE_DISABLE (2)
#define REOMP_ENV_NAME_METHOD "REOMP_METHOD"
#define REOMP_ENV_METHOD_CLOCK_CONCURRENT (0)
#define REOMP_ENV_METHOD_CLOCK (1)
#define REOMP_ENV_METHOD_TID   (2)

#define REOMP_ENV_METHOD_SCLOCK (3)
#define REOMP_ENV_NAME_MULTI_CLOCK "REOMP_MULTI_CLOCK"
#define REOMP_ENV_NAME_PROFILE "REOMP_PROFILE"
#define REOMP_ENV_NAME_DIR "REOMP_DIR"

#define REOMP_ENV_NAME_REPLAY_CKPT_ENABLE "REOMP_REPLAY_CKPT_ENABLE"
#define REOMP_ENV_NAME_REPLAY_CKPT_DIR "REOMP_REPLAY_CKPT_DIR"
#define REOMP_ENV_NAME_REPLAY_CKPT_EVENT_INTERVAL "REOMP_REPLAY_CKPT_EVENT_INTERVAL"
#define REOMP_ENV_NAME_REPLAY_RESTORE_FROM "REOMP_REPLAY_RESTORE_FROM"
#define REOMP_ENV_NAME_REPLAY_CKPT_MIN_REMAINING "REOMP_REPLAY_CKPT_MIN_REMAINING"
#define REOMP_ENV_NAME_REPLAY_CKPT_RUN_ID "REOMP_REPLAY_CKPT_RUN_ID"
#define REOMP_ENV_NAME_REPLAY_CKPT_HASH "REOMP_REPLAY_CKPT_HASH"

#define REOMP_ENV_NAME_RECORD_CKPT_ENABLE "REOMP_RECORD_CKPT_ENABLE"
#define REOMP_ENV_NAME_RECORD_CKPT_DIR "REOMP_RECORD_CKPT_DIR"
#define REOMP_ENV_NAME_RECORD_CKPT_EVENT_INTERVAL "REOMP_RECORD_CKPT_EVENT_INTERVAL"
#define REOMP_ENV_NAME_RECORD_RESTORE_FROM "REOMP_RECORD_RESTORE_FROM"
#define REOMP_ENV_NAME_RECORD_CKPT_MIN_REMAINING "REOMP_RECORD_CKPT_MIN_REMAINING"
#define REOMP_ENV_NAME_RECORD_CKPT_RUN_ID "REOMP_RECORD_CKPT_RUN_ID"
#define REOMP_ENV_NAME_RECORD_CKPT_HASH "REOMP_RECORD_CKPT_HASH"

#define REOMP_PATH_FORMAT ("%s/rank_%d-tid_%d.reomp")


typedef struct {
  int   mode;
  int method;
  int profile_level = 0;
  char* record_dir;
  int multi_clock;

  int replay_ckpt_enable;
  bool replay_ckpt_legacy;
  char* replay_ckpt_dir;
  long replay_ckpt_event_interval;
  char* replay_restore_from;
  size_t replay_ckpt_min_remaining;
  char* replay_ckpt_run_id;
  char* replay_ckpt_hash;

  int record_ckpt_enable;
  char* record_ckpt_dir;
  int record_ckpt_event_interval;
  char* record_restore_from;
  size_t record_ckpt_min_remaining;
  char* record_ckpt_run_id;
  char* record_ckpt_hash;
} reomp_config_t;

extern reomp_config_t reomp_config;

void reomp_config_init();

#endif
