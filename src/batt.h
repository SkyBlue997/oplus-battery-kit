/* 运行时：协议开关、温度伪装、充电限流、协议认证、状态读取、恒压守护 */
#ifndef OBK_BATT_H
#define OBK_BATT_H

#include "common.h"
#include "cfg.h"

/* 开关的落点，来自 profiles/nodes.conf。同一个 key 可以有多行候选，取第一个存在的。
 *   votable=<名称>              驱动的投票器，关闭时强制置位，开启时撤销强制
 *   path=<节点> on=<值> off=<值>  普通可写节点 */
typedef struct node_cand {
    char *key;
    char *votable;
    char *path;
    char *on;
    char *off;
    struct node_cand *next;
} node_cand;

node_cand *nodes_load(const char *dir);
void       nodes_free(node_cand *n);
node_cand *nodes_find(node_cand *list, const char *key);

int  batt_switch_set(node_cand *list, const char *key, int on);   /* 0 成功，-1 无可用节点或写入未生效 */
int  batt_switch_get(node_cand *list, const char *key);           /* 1 开 0 关 -1 未知 */

/* 投票器状态：生效值与生效的投票者。读不到返回 -1 */
int  vote_effective(const char *votable, long *val, char *who, size_t n);

/* 温度伪装：写 /proc/shell-temp 后置权限 0000 锁死 */
int  batt_faketemp_set(int on, int milli_c);
int  batt_faketemp_get(void);

/* 把系统下发的充电限流置为不限，并收回相关节点的写权限 */
int  batt_lockvotes(int on);

int  batt_auth(const char *which);           /* 协议认证数据下发 */
int  batt_refresh_deep_dischg(void);         /* 深放计数刷新，使新的策略表立即重算 */

typedef struct {
    long soc, real_soc, cc, fcc, rm, soh;
    long vbat_uv, vbat_now, curr_now, temp;
    long usb_online, cpa_power, ttf;
    long deep_dischg;
    int  session;            /* 0 无快充会话 1 UFCS 2 PPS -1 未知 */
    long limit_ma;           /* 当前快充限流，-1 未知 */
    char limit_by[48];       /* 是哪一路投票在限流 */
    char batt_type[64];
    char manu_date[32];
    char status[32];
} batt_status;

void batt_read_status(batt_status *s);
void batt_status_json(const batt_status *s, buf_t *b);

/* 恒压守护。foreground 为 0 时脱离终端在后台运行，确认已就绪后才返回 */
int  batt_daemon(cfg_t *c, cfg_t *def, node_cand *nodes, int foreground);
int  batt_daemon_pid(void);                  /* 运行中的守护 pid，0 表示未运行 */
int  batt_daemon_stop(void);                 /* 停止并等待其释放控制 */

#endif
