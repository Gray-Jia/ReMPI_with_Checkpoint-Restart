#include <stdlib.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>

#include "reomp_config.h"
#include "reomp_profile.h"
#include "mutil.h"

reomp_config_t reomp_config;

void reomp_config_init()
{
  char *env;
  struct stat st;

  /* RR mode */
  if (!(env = getenv(REOMP_ENV_NAME_MODE))) {
    reomp_config.mode = REOMP_ENV_MODE_DISABLE;
  } else if (!strcmp(env, "record") || atoi(env) == REOMP_ENV_MODE_RECORD) {
    reomp_config.mode = REOMP_ENV_MODE_RECORD;
  } else if (!strcmp(env, "replay") || atoi(env) == REOMP_ENV_MODE_REPLAY) {
    reomp_config.mode = REOMP_ENV_MODE_REPLAY;
  } else if (!strcmp(env, "disable") || atoi(env) == REOMP_ENV_MODE_DISABLE) {
    reomp_config.mode = REOMP_ENV_MODE_DISABLE;
  } else {
    MUTIL_DBG("Unknown REOMP_MODE: %s", env);
    MUTIL_ERR("Set REOMP_MODE=<0(record)|1(replay)\n");
  }

  /* RR method*/
  if (!(env = getenv(REOMP_ENV_NAME_METHOD))) {
    reomp_config.method = REOMP_ENV_METHOD_CLOCK_CONCURRENT;
  } else {
    reomp_config.method = atoi(env);
  }

  /* RR multi clock*/
  if (!(env = getenv(REOMP_ENV_NAME_MULTI_CLOCK))) {
    reomp_config.multi_clock = 0;
  } else {
    reomp_config.multi_clock = atoi(env);
  }

  /* RR profile */
  if (!(env = getenv(REOMP_ENV_NAME_PROFILE))) {
    reomp_config.profile_level = 0;
  } else {
    reomp_config.profile_level = atoi(env);
  }

  /* RR dir */
  if (!(env = getenv(REOMP_ENV_NAME_DIR))) {
    reomp_config.record_dir = (char*)".";
  } else {
    reomp_config.record_dir = env;
  }

  /* Replay checkpoint config */
  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_ENABLE))) {
    reomp_config.replay_ckpt_enable = 0;
  } else {
    reomp_config.replay_ckpt_enable = atoi(env);
  }

  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_DIR))) {
    reomp_config.replay_ckpt_dir = (char*)"reomp_ckpt";
  } else {
    reomp_config.replay_ckpt_dir = env;
  }

  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_EVENT_INTERVAL))) {
    reomp_config.replay_ckpt_event_interval = 0;
  } else {
    reomp_config.replay_ckpt_event_interval = atol(env);
  }

  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_RESTORE_FROM))) {
    reomp_config.replay_restore_from = (char*)"latest";
  } else {
    reomp_config.replay_restore_from = env;
  }

  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_MIN_REMAINING))) {
    reomp_config.replay_ckpt_min_remaining = 0;
  } else {
    reomp_config.replay_ckpt_min_remaining = (size_t)atoll(env);
  }

  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_RUN_ID))) {
    reomp_config.replay_ckpt_run_id = (char*)"";
  } else {
    reomp_config.replay_ckpt_run_id = env;
  }

  if (!(env = getenv(REOMP_ENV_NAME_REPLAY_CKPT_HASH))) {
    reomp_config.replay_ckpt_hash = (char*)"none";
  } else {
    reomp_config.replay_ckpt_hash = env;
  }

  // Replay configurations without a run ID use the original A/B checkpoints.
  reomp_config.replay_ckpt_legacy = reomp_config.mode == REOMP_ENV_MODE_REPLAY
      && reomp_config.replay_ckpt_enable && reomp_config.replay_ckpt_run_id[0] == '\0';
  if (reomp_config.replay_ckpt_legacy) {
    if (getenv(REOMP_ENV_NAME_REPLAY_CKPT_DIR) == NULL) {
      reomp_config.replay_ckpt_dir = reomp_config.record_dir;
    }
    if (stat(reomp_config.replay_ckpt_dir, &st) != 0
        && mkdir(reomp_config.replay_ckpt_dir, S_IRWXU) < 0 && errno != EEXIST) {
      MUTIL_ERR("Failed to make checkpoint directory: path=%s: %s",
                reomp_config.replay_ckpt_dir, strerror(errno));
    }
  }

  /* Record checkpoint config */
  if (!(env = getenv(REOMP_ENV_NAME_RECORD_CKPT_ENABLE))) {
    reomp_config.record_ckpt_enable = 0;
  } else {
    reomp_config.record_ckpt_enable = atoi(env);
  }

  if (!(env = getenv(REOMP_ENV_NAME_RECORD_CKPT_DIR))) {
    reomp_config.record_ckpt_dir = (char*)"reomp_ckpt";
  } else {
    reomp_config.record_ckpt_dir = env;
  }

  if (!(env = getenv(REOMP_ENV_NAME_RECORD_CKPT_EVENT_INTERVAL))) {
    reomp_config.record_ckpt_event_interval = 0;
  } else {
    reomp_config.record_ckpt_event_interval = atoi(env);
  }

  if (!(env = getenv(REOMP_ENV_NAME_RECORD_RESTORE_FROM))) {
    reomp_config.record_restore_from = (char*)"latest";
  } else {
    reomp_config.record_restore_from = env;
  }

  if (!(env = getenv(REOMP_ENV_NAME_RECORD_CKPT_MIN_REMAINING))) {
    reomp_config.record_ckpt_min_remaining = 0;
  } else {
    reomp_config.record_ckpt_min_remaining = (size_t)atoll(env);
  }

  if (!(env = getenv(REOMP_ENV_NAME_RECORD_CKPT_RUN_ID))) {
    reomp_config.record_ckpt_run_id = (char*)"";
  } else {
    reomp_config.record_ckpt_run_id = env;
  }

  if (!(env = getenv(REOMP_ENV_NAME_RECORD_CKPT_HASH))) {
    reomp_config.record_ckpt_hash = (char*)"none";
  } else {
    reomp_config.record_ckpt_hash = env;
  }

  if (stat(reomp_config.record_dir, &st) != 0) {
    if (mkdir(reomp_config.record_dir, S_IRWXU) < 0) {
      if (errno != EEXIST) {
	MUTIL_ERR("Failded to make directory: path=%s: %s", reomp_config.record_dir, strerror(errno));
      }
    }
  }

  MUTIL_PRT("=============================");
  MUTIL_PRT("ReOMP mode   : %s=%d", REOMP_ENV_NAME_MODE, reomp_config.mode);
  MUTIL_PRT("ReOMP method : %s=%d", REOMP_ENV_NAME_METHOD, reomp_config.method);
#ifdef REOMP_PROFILE_ENABLE
  MUTIL_PRT("ReOMP profile level: %s=%d", REOMP_ENV_NAME_PROFILE, reomp_config.profile_level);
#else
  MUTIL_PRT("ReOMP profile level: %s is not defined", REOMP_ENV_NAME_PROFILE);
#endif
  MUTIL_PRT("ReOMP dir    : %s=%s", REOMP_ENV_NAME_DIR, reomp_config.record_dir);
  MUTIL_PRT("ReOMP replay ckpt enable  : %s=%d", REOMP_ENV_NAME_REPLAY_CKPT_ENABLE, reomp_config.replay_ckpt_enable);
  MUTIL_PRT("ReOMP replay ckpt dir     : %s=%s", REOMP_ENV_NAME_REPLAY_CKPT_DIR, reomp_config.replay_ckpt_dir);
  MUTIL_PRT("ReOMP replay ckpt interval: %s=%ld", REOMP_ENV_NAME_REPLAY_CKPT_EVENT_INTERVAL, reomp_config.replay_ckpt_event_interval);
  MUTIL_PRT("ReOMP replay restore from : %s=%s", REOMP_ENV_NAME_REPLAY_RESTORE_FROM, reomp_config.replay_restore_from);
  MUTIL_PRT("ReOMP replay ckpt min rem : %s=%zu", REOMP_ENV_NAME_REPLAY_CKPT_MIN_REMAINING, reomp_config.replay_ckpt_min_remaining);
  MUTIL_PRT("ReOMP replay run id       : %s=%s", REOMP_ENV_NAME_REPLAY_CKPT_RUN_ID, reomp_config.replay_ckpt_run_id);
  MUTIL_PRT("ReOMP replay ckpt hash    : %s=%s", REOMP_ENV_NAME_REPLAY_CKPT_HASH, reomp_config.replay_ckpt_hash);
  MUTIL_PRT("ReOMP record ckpt enable  : %s=%d", REOMP_ENV_NAME_RECORD_CKPT_ENABLE, reomp_config.record_ckpt_enable);
  MUTIL_PRT("ReOMP record ckpt dir     : %s=%s", REOMP_ENV_NAME_RECORD_CKPT_DIR, reomp_config.record_ckpt_dir);
  MUTIL_PRT("ReOMP record ckpt interval: %s=%d", REOMP_ENV_NAME_RECORD_CKPT_EVENT_INTERVAL, reomp_config.record_ckpt_event_interval);
  MUTIL_PRT("ReOMP record restore from : %s=%s", REOMP_ENV_NAME_RECORD_RESTORE_FROM, reomp_config.record_restore_from);
  MUTIL_PRT("ReOMP record ckpt min rem : %s=%zu", REOMP_ENV_NAME_RECORD_CKPT_MIN_REMAINING, reomp_config.record_ckpt_min_remaining);
  MUTIL_PRT("ReOMP record run id       : %s=%s", REOMP_ENV_NAME_RECORD_CKPT_RUN_ID, reomp_config.record_ckpt_run_id);
  MUTIL_PRT("ReOMP record ckpt hash    : %s=%s", REOMP_ENV_NAME_RECORD_CKPT_HASH, reomp_config.record_ckpt_hash);
  MUTIL_PRT("=============================");

  return;
}
