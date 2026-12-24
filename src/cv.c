#include "cv.h"

const char *cv_state_name(cv_state s)
{
    switch (s) {
    case CV_RISE:    return "升流";
    case CV_HOLD:    return "恒压";
    case CV_TRICKLE: return "涓流";
    case CV_FULL:    return "已满";
    default:         return "空闲";
    }
}

/* 连续多少次满足条件才算数，避免电压电流的瞬时抖动 */
#define CONFIRM 3

static long clamp(long v, long lo, long hi) { return v < lo ? lo : v > hi ? hi : v; }

int cv_step(const cv_params *p, cv_ctx *c, const cv_input *in)
{
    long lo  = in->floor_ma > 0 ? in->floor_ma : 100;
    long cap = in->pps ? p->imax_pps : p->imax_ufcs;
    long red = 0;
    for (int i = 0; i < p->ntemp; i++)
        if (in->temp >= p->trange[i] * 10) red = p->toff[i];
    cap = clamp(cap - red, lo, cap > lo ? cap : lo);

    cv_state from = c->st;
    int to_trickle = in->soc >= p->tc_soc && in->vbat >= p->tc_vol;

    switch (c->st) {
    case CV_IDLE:
        c->target = cap;
        c->st = CV_RISE;
        break;

    case CV_RISE:
        if (to_trickle)               { c->st = CV_TRICKLE; break; }
        if (in->vbat >= p->cv_vol)    { c->st = CV_HOLD; break; }
        if (in->vbat < p->rise_wait)  c->target = cap;
        else if (++c->wait >= (in->vbat < p->rise_quick ? p->inc_wait : p->inc_wait * 2)) {
            c->wait = 0;
            c->target += in->vbat < p->rise_quick ? p->inc_step : p->inc_step / 2;
        }
        break;

    case CV_HOLD:
        if (to_trickle)                    { c->st = CV_TRICKLE; break; }
        if (in->vbat < p->rise_quick)      { c->st = CV_RISE; break; }
        if (in->vbat >= p->full_thr)       c->target -= p->dec_step * 2;
        else if (in->vbat >= p->cv_vol)    c->target -= p->dec_step;
        else if (in->vbat < p->cv_vol - 30 && ++c->wait >= p->inc_wait) {
            c->wait = 0;
            c->target += p->inc_step;
        }
        break;

    case CV_TRICKLE:
        if (in->vbat >= p->full_thr)       c->target -= p->dec_step;
        else if (in->vbat >= p->cv_vol)    c->target -= p->dec_step / 2;
        else if (in->vbat < p->tc_vfull && ++c->wait >= p->inc_wait) {
            c->wait = 0;
            c->target += p->inc_step / 2;
        }
        break;

    case CV_FULL:
        return 0;
    }

    if (c->st == CV_HOLD || c->st == CV_TRICKLE) {
        c->target = clamp(c->target, lo, p->cv_max > lo ? p->cv_max : lo);
        /* 两种情况算充满：电流自然降到判满值；或限流已收到最低，电压仍顶在目标上 */
        int by_curr = c->st == CV_TRICKLE && in->ibat <= p->tc_full && in->vbat >= p->tc_vfull;
        int by_volt = c->target <= lo && in->vbat >= p->cv_vol;
        c->full = (by_curr || by_volt) ? c->full + 1 : 0;
        if (c->full >= CONFIRM) c->st = CV_FULL;
    } else c->full = 0;
    c->target = clamp(c->target, lo, cap);

    if (c->st != from) { c->wait = 0; if (c->st != CV_FULL) c->full = 0; return 1; }
    return 0;
}
