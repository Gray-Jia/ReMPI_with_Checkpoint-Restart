#ifndef REOMP_REPLAY_CKPT_H_
#define REOMP_REPLAY_CKPT_H_

void reomp_replay_ckpt_init();
void reomp_replay_ckpt_finalize();
void reomp_replay_ckpt_on_control(int control);
void reomp_replay_ckpt_request();
void reomp_replay_ckpt_maybe_restore();

#endif
