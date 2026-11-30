#ifndef NVN_RW_H
#define NVN_RW_H
/* SPLAT_SECLOG render split (2026-11-29): the render thread's wall time in QPC ticks (nvn_gl.c render_loop + nvn_vk_draw.c) */
enum { RW_IDLE, RW_SUBMIT, RW_PRESENT, RW_SYNCJOB, RW_OTHER,                 /* the loop: these add up to its wall time */
       RW_FENCE, RW_SYNCFENCE, RW_QSUBMIT, RW_ACQUIRE, RW_QPRESENT,          /* blocking calls inside the jobs */
       RW_QLAT, RW_WAITEDRUN, RW_NWAITED, RW_NASYNC, RW_N };                  /* waited-for jobs: queued time, run time, counts */
extern LONG64 g_rw[RW_N];
#endif
