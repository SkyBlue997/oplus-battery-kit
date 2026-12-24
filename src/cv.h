/* 恒压涓流控制律。只做决策，不碰任何节点，便于脱离设备验证 */
#ifndef OBK_CV_H
#define OBK_CV_H

typedef enum { CV_IDLE = 0, CV_RISE, CV_HOLD, CV_TRICKLE, CV_FULL } cv_state;
const char *cv_state_name(cv_state s);

#define CV_TEMP_MAX 8

typedef struct {
    long imax_ufcs, imax_pps;        /* 两种协议各自的上限，mA */
    long inc_step, dec_step, inc_wait;
    long cv_vol, cv_max;             /* 恒压目标 mV，进入恒压后的上限 mA */
    long tc_vol, tc_soc;             /* 进入涓流的电压与电量 */
    long tc_full, tc_vfull;          /* 判满：电池电流不高于 / 电压不低于 */
    long full_thr;                   /* 超过该电压时加速收流 */
    long rise_quick, rise_wait;
    long trange[CV_TEMP_MAX], toff[CV_TEMP_MAX];   /* 温度档位（摄氏度）与对应的减流量 */
    int  ntemp;
} cv_params;

typedef struct {
    int  pps;                        /* 1 PPS，0 UFCS */
    long vbat, ibat, soc, temp;      /* mV、mA（取绝对值）、%、0.1 摄氏度 */
    long floor_ma;                   /* 驱动接受的最小限流 */
} cv_input;

typedef struct {
    cv_state st;
    long     target;                 /* 当前限流 mA */
    int      wait, full;
} cv_ctx;

/* 走一步。返回 1 表示状态发生了切换 */
int cv_step(const cv_params *p, cv_ctx *c, const cv_input *in);

#endif
