#include "batt.h"
#include "cv.h"
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>
#include <stdarg.h>

#define OC_COMMON  "/sys/class/oplus_chg/common"
#define OC_BATT    "/sys/class/oplus_chg/battery"
#define PS_BATT    "/sys/class/power_supply/battery"
#define PS_USB     "/sys/class/power_supply/usb"
#define VOTE_DIR   "/proc/oplus-votable"

/* ------------------------------------------------------------ 小工具 -- */

static int node_exists(const char *abs)
{
    char *p = sys_path(abs);
    int r = file_exists(p);
    free(p);
    return r;
}

static char *node_read(const char *abs)
{
    char *p = sys_path(abs);
    char *s = read_line_file(p);
    free(p);
    return s;
}

static long read_long(const char *abs, long dflt)
{
    char *s = node_read(abs);
    if (!s) return dflt;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    long r = (end == s) ? dflt : v;
    free(s);
    return r;
}

static long read_long2(const char *dir, const char *name, long dflt)
{
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return read_long(p, dflt);
}

static void read_str2(const char *dir, const char *name, char *out, size_t n)
{
    char p[256];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    char *s = node_read(p);
    snprintf(out, n, "%s", s ? s : "");
    free(s);
}

static int write_str(const char *abs, const char *val)
{
    char *p = sys_path(abs);
    int fd = open(p, O_WRONLY | O_TRUNC | O_CLOEXEC);
    free(p);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return n > 0 ? 0 : -1;
}

static int write_long(const char *abs, long v)
{
    char t[32];
    snprintf(t, sizeof(t), "%ld", v);
    return write_str(abs, t);
}

static int node_chmod(const char *abs, mode_t m)
{
    char *p = sys_path(abs);
    int r = chmod(p, m);
    free(p);
    return r;
}

/* -------------------------------------------------------------- 投票器 -- */
/* 充电驱动把每个投票器都放在 /proc/oplus-votable/<名称>/ 下：
 *   status        每个投票者的状态，末行是生效结果
 *   force_val     强制值
 *   force_active  写 1 用强制值覆盖全部投票，写 0 恢复正常投票 */

static void vote_path(char *out, size_t n, const char *name, const char *leaf)
{
    snprintf(out, n, VOTE_DIR "/%s/%s", name, leaf);
}

static int vote_exists(const char *name)
{
    char p[192];
    vote_path(p, sizeof(p), name, "force_active");
    return node_exists(p);
}

static int vote_forced(const char *name)
{
    char p[192];
    vote_path(p, sizeof(p), name, "force_active");
    return read_long(p, -1);
}

/* 撤销或施加强制。只在状态需要变化时才写 */
static int vote_force(const char *name, int active)
{
    char pv[192], pa[192];
    vote_path(pv, sizeof(pv), name, "force_val");
    vote_path(pa, sizeof(pa), name, "force_active");
    if (!node_exists(pa)) return -1;
    if (!active) {
        if (read_long(pa, 0) == 0) return 0;
        return write_str(pa, "0");
    }
    if (write_str(pv, "1") != 0 || write_str(pa, "1") != 0) return -1;
    return read_long(pa, 0) == 1 ? 0 : -1;
}

/* 在 status 里找一行。client 为 NULL 时取生效结果 */
static int vote_status(const char *name, const char *client, long *val, char *who, size_t n)
{
    char p[192], pat[128];
    vote_path(p, sizeof(p), name, "status");
    char *full = sys_path(p);
    buf_t b;
    int rc = file_read(full, &b);
    free(full);
    if (rc != 0) return -1;
    buf_u8(&b, 0);
    rc = -1;
    if (client) snprintf(pat, sizeof(pat), "%s: %s:", name, client);
    else        snprintf(pat, sizeof(pat), "%s: effective=", name);
    char *hit = strstr((char *)b.data, pat);
    if (hit) {
        char *nl = strchr(hit, '\n');
        if (nl) *nl = 0;
        char *v = strstr(hit, " v=");
        int on = client ? strstr(hit, "en=1") != NULL : 1;
        if (v && on) {
            *val = strtol(v + 3, NULL, 10);
            rc = 0;
            if (who && !client) {
                const char *s = hit + strlen(pat);
                size_t l = strcspn(s, " ");
                snprintf(who, n, "%.*s", (int)(l < n ? l : n - 1), s);
            }
        }
    }
    buf_free(&b);
    return rc;
}

int vote_effective(const char *votable, long *val, char *who, size_t n)
{
    return vote_status(votable, NULL, val, who, n);
}

/* ---------------------------------------------------- 节点候选表 ------ */

static void cand_free(node_cand *c)
{
    free(c->key); free(c->votable); free(c->path); free(c->on); free(c->off); free(c);
}

node_cand *nodes_load(const char *dir)
{
    char *p = path_join(dir, "nodes.conf");
    buf_t b;
    node_cand *head = NULL, **tail = &head;
    if (file_read(p, &b) == 0) {
        buf_u8(&b, 0);
        char *s = (char *)b.data;
        while (s && *s) {
            char *nl = strchr(s, '\n');
            if (nl) *nl = 0;
            char *h = strchr(s, '#');
            if (h) *h = 0;
            char *L = str_trim(s);
            if (*L) {
                int n = 0;
                char **v = str_split(L, ' ', &n);
                node_cand *c = xcalloc(1, sizeof(node_cand));
                for (int i = 0; i < n; i++) {
                    char *t = str_trim(v[i]);
                    if (!*t) continue;
                    char *eq = strchr(t, '=');
                    if (!eq) { if (!c->key) c->key = xstrdup(t); continue; }
                    *eq = 0;
                    char **slot = str_eq(t, "path") ? &c->path : str_eq(t, "votable") ? &c->votable :
                                  str_eq(t, "on") ? &c->on : str_eq(t, "off") ? &c->off : NULL;
                    if (slot) { free(*slot); *slot = xstrdup(eq + 1); }
                }
                str_split_free(v, n);
                if (c->key && (c->path || c->votable)) {
                    if (!c->on)  c->on  = xstrdup("1");
                    if (!c->off) c->off = xstrdup("0");
                    *tail = c; tail = &c->next;
                } else cand_free(c);
            }
            s = nl ? nl + 1 : NULL;
        }
        buf_free(&b);
    }
    free(p);
    return head;
}

void nodes_free(node_cand *n)
{
    while (n) { node_cand *x = n->next; cand_free(n); n = x; }
}

node_cand *nodes_find(node_cand *list, const char *key)
{
    for (node_cand *c = list; c; c = c->next)
        if (str_eq(c->key, key) && (c->votable ? vote_exists(c->votable) : node_exists(c->path))) return c;
    return NULL;
}

int batt_switch_get(node_cand *list, const char *key)
{
    node_cand *c = nodes_find(list, key);
    if (!c) return -1;
    if (c->votable) return vote_forced(c->votable) == 1 ? 0 : 1;
    char *s = node_read(c->path);
    if (!s) return -1;
    int r = str_eq(s, c->on) ? 1 : str_eq(s, c->off) ? 0 : -1;
    free(s);
    return r;
}

int batt_switch_set(node_cand *list, const char *key, int on)
{
    node_cand *c = nodes_find(list, key);
    if (!c) return -1;
    if (c->votable) return vote_force(c->votable, !on);
    node_chmod(c->path, 0644);
    return write_str(c->path, on ? c->on : c->off);
}

/* ------------------------------------------------------- 温度伪装 ---- */

#define SHELL_TEMP "/proc/shell-temp"

int batt_faketemp_set(int on, int milli_c)
{
    if (!node_exists(SHELL_TEMP)) return -1;
    if (!on) return node_chmod(SHELL_TEMP, 0666);
    if (node_chmod(SHELL_TEMP, 0644) != 0) return -1;
    for (int i = 0; i < 3; i++) {
        char t[64];
        snprintf(t, sizeof(t), "%d %d", i, milli_c);
        write_str(SHELL_TEMP, t);
    }
    return node_chmod(SHELL_TEMP, 0000);   /* 锁死，防止系统写回 */
}

int batt_faketemp_get(void)
{
    struct stat st;
    char *p = sys_path(SHELL_TEMP);
    int r = stat(p, &st);
    free(p);
    if (r != 0) return -1;
    return (st.st_mode & 0777) == 0 ? 1 : 0;
}

/* --------------------------------------------------------- 充电限流 ---- */
/* bcc_current 的单位是 0.1A 电池电流，驱动换算成输入端电流后作为 BCC 一路参与
 * 「取最小值」投票：只能把电流往下压，线材、温度、适配器等其他限制始终有效。
 * 写 0 表示撤销这一路投票，而不是停止充电。 */

#define BCC            OC_BATT "/bcc_current"
#define BCC_UNLIMITED  13700      /* 远高于硬件能力，等同于不限 */
#define BCC_MIN        10         /* 官方对这一路的下限，即 1A */
#define BCC_CLIENT     "BCC_VOTER"

static void bcc_write(long v)
{
    node_chmod(BCC, 0644);
    write_long(BCC, v);
    node_chmod(BCC, 0400);
}

int batt_lockvotes(int on)
{
    static const char *others[] = { OC_BATT "/cool_down", OC_BATT "/normal_cool_down", NULL };
    if (!node_exists(BCC)) return -1;
    for (int i = 0; others[i]; i++) {
        node_chmod(others[i], 0644);
        if (on) { write_long(others[i], 0); node_chmod(others[i], 0400); }
    }
    if (on) bcc_write(BCC_UNLIMITED);
    else { node_chmod(BCC, 0644); write_long(BCC, 0); }
    node_chmod(PS_BATT "/current_now", on ? 0444 : 0644);
    return 0;
}

/* -------------------------------------------------------- 协议认证 -- */
/* 载荷保存在 profiles/auth_<which>.bin，未提供则跳过。 */

static int do_auth(const char *dev, unsigned long req, const uint8_t *p, size_t n)
{
    int fd = open(dev, O_RDWR);
    if (fd < 0) return -1;
    uint8_t buf[64];
    memset(buf, 0, sizeof(buf));
    if (n > sizeof(buf)) n = sizeof(buf);
    memcpy(buf, p, n);
    int rc = ioctl(fd, req, buf);
    close(fd);
    return rc < 0 ? -1 : 0;
}

int batt_auth(const char *which)
{
    char *dir = obk_prof_dir();
    char fn[128];
    snprintf(fn, sizeof(fn), "auth_%s.bin", which);
    char *p = path_join(dir, fn);
    free(dir);
    buf_t b;
    int rc = file_read(p, &b);
    free(p);
    if (rc != 0) { err("缺少 %s 认证载荷", which); return -1; }

    unsigned long req;
    const char *dev;
    if (str_eq(which, "ufcs")) { dev = "/dev/ufcs_dev"; req = 0x40016601UL; }
    else if (str_eq(which, "sec")) { dev = "/dev/sec_dev"; req = 0x40017301UL; }
    else { buf_free(&b); err("未知通道 %s", which); return -1; }

    rc = do_auth(dev, req, b.data, b.len);
    buf_free(&b);
    return rc;
}

/* ---------------------------------------------------- 深放计数刷新 -- */

int batt_refresh_deep_dischg(void)
{
    const char *cnt = OC_COMMON "/deep_dischg_counts";
    const char *cal = OC_COMMON "/deep_dischg_count_cali";
    if (!node_exists(cnt) || !node_exists(cal)) return -1;
    long origin = read_long(cnt, -1);
    if (origin < 0) return -1;
    /* 写 1 -> 开校准 -> 写回原值 -> 关校准，促使驱动按新策略表重算
       截止电压与 FCC 修正。刻意保留原始计数，不做归零。 */
    write_long(cnt, 1);
    write_long(cal, 1);
    write_long(cnt, origin);
    write_long(cal, 0);
    return 0;
}

/* ------------------------------------------------------------ 状态 -- */

/* ppschg_ing 的取值：1 2 为 PPS，其余非零为 UFCS */
static int fast_session(void)
{
    long v = read_long(OC_BATT "/ppschg_ing", -1);
    if (v < 0) return -1;
    return v == 0 ? 0 : (v == 1 || v == 2) ? 2 : 1;
}

void batt_read_status(batt_status *s)
{
    memset(s, 0, sizeof(*s));
    s->soc        = read_long2(PS_BATT, "capacity", -1);
    s->real_soc   = read_long2(OC_BATT, "chip_soc", -1);
    s->cc         = read_long2(OC_BATT, "battery_cc", -1);
    s->fcc        = read_long2(OC_BATT, "battery_fcc", -1);
    s->rm         = read_long2(OC_BATT, "battery_rm", -1);
    s->soh        = read_long2(OC_BATT, "battery_soh", -1);
    s->vbat_uv    = read_long2(OC_BATT, "vbat_uv", -1);
    s->vbat_now   = read_long2(PS_BATT, "voltage_now", -1);
    s->curr_now   = read_long2(PS_BATT, "current_now", -1);
    s->temp       = read_long2(PS_BATT, "temp", -1000);
    s->ttf        = read_long2(PS_BATT, "time_to_full_avg", -1);
    s->usb_online = read_long2(PS_USB, "online", -1);
    s->cpa_power  = read_long2(OC_COMMON, "cpa_power", -1);
    s->deep_dischg= read_long2(OC_COMMON, "deep_dischg_counts", -1);
    s->session    = fast_session();
    s->limit_ma   = -1;
    if (s->session > 0)
        vote_effective(s->session == 2 ? "PPS_CURR" : "UFCS_CURR",
                       &s->limit_ma, s->limit_by, sizeof(s->limit_by));
    read_str2(OC_BATT, "battery_type", s->batt_type, sizeof(s->batt_type));
    read_str2(OC_BATT, "battery_manu_date", s->manu_date, sizeof(s->manu_date));
    read_str2(PS_BATT, "status", s->status, sizeof(s->status));

    /* voltage_now 有的机型是微伏，归一到毫伏 */
    if (s->vbat_now > 100000) s->vbat_now /= 1000;
    if (s->curr_now > 100000 || s->curr_now < -100000) s->curr_now /= 1000;
}

void batt_status_json(const batt_status *s, buf_t *b)
{
    buf_printf(b, "{\n");
    buf_printf(b, "  \"soc\": %ld,\n", s->soc);
    buf_printf(b, "  \"real_soc\": %ld,\n", s->real_soc);
    buf_printf(b, "  \"cycle_count\": %ld,\n", s->cc);
    buf_printf(b, "  \"fcc\": %ld,\n", s->fcc);
    buf_printf(b, "  \"rm\": %ld,\n", s->rm);
    buf_printf(b, "  \"soh\": %ld,\n", s->soh);
    buf_printf(b, "  \"vbat_uv\": %ld,\n", s->vbat_uv);
    buf_printf(b, "  \"vbat_mv\": %ld,\n", s->vbat_now);
    buf_printf(b, "  \"current_ma\": %ld,\n", s->curr_now);
    buf_printf(b, "  \"temp_dc\": %ld,\n", s->temp);
    buf_printf(b, "  \"usb_online\": %ld,\n", s->usb_online);
    buf_printf(b, "  \"cpa_power\": %ld,\n", s->cpa_power);
    buf_printf(b, "  \"time_to_full\": %ld,\n", s->ttf);
    buf_printf(b, "  \"deep_dischg\": %ld,\n", s->deep_dischg);
    buf_printf(b, "  \"session\": \"%s\",\n", s->session == 1 ? "ufcs" : s->session == 2 ? "pps" : "");
    buf_printf(b, "  \"limit_ma\": %ld,\n", s->limit_ma);
    buf_printf(b, "  \"limit_by\": ");       json_escape(b, s->limit_by);
    buf_printf(b, ",\n  \"battery_type\": "); json_escape(b, s->batt_type);
    buf_printf(b, ",\n  \"manu_date\": ");    json_escape(b, s->manu_date);
    buf_printf(b, ",\n  \"status\": ");       json_escape(b, s->status);
    buf_printf(b, "\n}\n");
}

/* ==================================================== 恒压守护 ==== */

static volatile sig_atomic_t g_stop = 0;
static void on_sig(int s) { (void)s; g_stop = 1; }

static void daemon_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void daemon_log(const char *fmt, ...)
{
    char line[320], hdr[64];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    char *p = obk_path("daemon.log");
    long sz = file_size(p);
    int fd = open(p, O_WRONLY | O_CREAT | O_CLOEXEC | (sz > 512 * 1024 ? O_TRUNC : O_APPEND), 0644);
    free(p);
    if (fd < 0) return;
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(hdr, sizeof(hdr), "[%Y-%m-%d %H:%M:%S] ", &tmv);
    buf_t b; buf_init(&b);
    buf_printf(&b, "%s%s\n", hdr, line);
    ssize_t ignored = write(fd, b.data, b.len);
    (void)ignored;
    buf_free(&b);
    close(fd);
}

/* 单实例靠文件锁而不是 pid 是否存在：pid 会被别的进程复用（重启后尤其如此），
 * 而锁随进程结束自动释放，残留的 pid 文件不会造成误判。 */
static int daemon_lock(void)
{
    char *p = obk_path("daemon.pid");
    mkdir_p(g_root);
    int fd = open(p, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    free(p);
    if (fd < 0) return -1;
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) { close(fd); return -1; }
    return fd;
}

int batt_daemon_pid(void)
{
    char *p = obk_path("daemon.pid");
    int fd = open(p, O_RDWR | O_CLOEXEC), pid = 0;
    if (fd >= 0) {
        if (flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK) {
            char *s = read_line_file(p);
            pid = s ? atoi(s) : 0;
            free(s);
        }
        close(fd);
    }
    free(p);
    return pid > 0 ? pid : 0;
}

static void nap_ms(long ms)
{
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

int batt_daemon_stop(void)
{
    int pid = batt_daemon_pid();
    if (!pid || kill(pid, SIGTERM) != 0) return -1;
    for (int i = 0; i < 50 && batt_daemon_pid(); i++) nap_ms(100);
    return batt_daemon_pid() ? -1 : 0;
}

static int parse_list(const char *s, long *out, int max)
{
    if (!s || !*s) return 0;
    int n = 0, cnt = 0;
    char **v = str_split(s, ',', &cnt);
    for (int i = 0; i < cnt && n < max; i++) {
        char *t = str_trim(v[i]);
        if (*t) out[n++] = strtol(t, NULL, 10);
    }
    str_split_free(v, cnt);
    return n;
}

static const char *param(cfg_t *c, cfg_t *def, const char *key)
{
    const char *v = cfg_get(c, key, NULL);
    return v && *v ? v : cfg_get(def, key, NULL);
}

static long param_num(cfg_t *c, cfg_t *def, const char *key, long lo, long hi, long dflt)
{
    const char *v = param(c, def, key);
    long n = v ? strtol(v, NULL, 10) : dflt;
    return n < lo || n > hi ? dflt : n;
}

static void load_params(cfg_t *c, cfg_t *def, cv_params *p)
{
    memset(p, 0, sizeof(*p));
    p->imax_ufcs  = param_num(c, def, "cv_ufcs_max_ma", 500, 20000, 9100);
    p->imax_pps   = param_num(c, def, "cv_pps_max_ma", 500, 20000, 5000);
    p->inc_step   = param_num(c, def, "cv_inc_step_ma", 10, 2000, 100);
    p->dec_step   = param_num(c, def, "cv_dec_step_ma", 10, 2000, 100);
    p->inc_wait   = param_num(c, def, "cv_curr_inc_wait_cycles", 1, 100, 4);
    p->cv_vol     = param_num(c, def, "cv_vol_mv", 4000, 4700, 4565);
    p->cv_max     = param_num(c, def, "cv_max_ma", 500, 20000, 5000);
    p->tc_vol     = param_num(c, def, "cv_tc_vol_thr_mv", 4000, 4700, 4500);
    p->tc_soc     = param_num(c, def, "cv_tc_thr_soc", 50, 100, 98);
    p->tc_full    = param_num(c, def, "cv_tc_full_ma", 50, 3000, 400);
    p->tc_vfull   = param_num(c, def, "cv_tc_vol_full_mv", 4000, 4700, 4485);
    p->full_thr   = param_num(c, def, "cv_batt_full_thr_mv", 4000, 4700, 4570);
    p->rise_quick = param_num(c, def, "cv_rise_quickstep_thr_mv", 3000, 4700, 4250);
    p->rise_wait  = param_num(c, def, "cv_rise_wait_thr_mv", 3000, 4700, 3800);
    /* 温度墙抬高后回退档位随之上移；用户自己设过的优先 */
    int therm = cfg_get_int(c, "batt_therm", 0) == 1;
    const char *tr = cfg_get(c, "cv_temp_range", NULL), *to = cfg_get(c, "cv_temp_curr_offset", NULL);
    if (!tr) tr = cfg_get(def, therm ? "cv_temp_range_therm" : "cv_temp_range", NULL);
    if (!to) to = cfg_get(def, therm ? "cv_temp_curr_offset_therm" : "cv_temp_curr_offset", NULL);
    int a = parse_list(tr, p->trange, CV_TEMP_MAX), b = parse_list(to, p->toff, CV_TEMP_MAX);
    p->ntemp = a == b ? a : 0;
    if (a != b) daemon_log("温度档位与减流量数量不一致，已停用温度回退");
}

typedef struct {
    cfg_t *c;
    int    lock;          /* 空闲时保持「不限并锁定」 */
    int    forced;        /* 判满后强制结束了快充 */
    long   factor;        /* 写 1 对应多少 mA 输入端限流：双电芯 100，单电芯 50 */
    int    calibrated;
} ctl_t;

/* 判满：与驱动自身的低电流判满做法一致，把两种快充协议置为禁用，回落到普通充电 */
static void session_end(ctl_t *k)
{
    int a = vote_force("UFCS_DISABLE", 1), b = vote_force("PPS_DISABLE", 1);
    k->forced = 1;
    if (a != 0 && b != 0) daemon_log("没有可用的协议投票器，只能保持最低限流");
}

/* 撤销判满时施加的禁用，但用户自己关掉的协议保持关闭 */
static void session_release(ctl_t *k)
{
    if (!cfg_get(k->c, "proto_ufcs", NULL) || cfg_get_int(k->c, "proto_ufcs", 1)) vote_force("UFCS_DISABLE", 0);
    if (!cfg_get(k->c, "proto_pps", NULL)  || cfg_get_int(k->c, "proto_pps", 1))  vote_force("PPS_DISABLE", 0);
    k->forced = 0;
}

static void limit_release(ctl_t *k)
{
    if (k->lock) bcc_write(BCC_UNLIMITED);
    else { node_chmod(BCC, 0644); write_long(BCC, 0); }
}

/* 下发限流，并从投票器读回驱动实际换算出的值来校准单位 */
static void limit_apply(ctl_t *k, long ma, int pps)
{
    long v = (ma + k->factor / 2) / k->factor;
    if (v < BCC_MIN) v = BCC_MIN;
    bcc_write(v);
    long got = 0;
    if (vote_status(pps ? "PPS_CURR" : "UFCS_CURR", BCC_CLIENT, &got, NULL, 0) != 0 || got <= 0) return;
    long f = got / v;
    if (f < 10 || f > 1000) return;
    if (!k->calibrated || f != k->factor) {
        daemon_log("限流单位校准: 写 %ld 生效 %ldmA", v, got);
        k->calibrated = 1;
        if (f != k->factor) {
            k->factor = f;
            v = (ma + f / 2) / f;
            bcc_write(v < BCC_MIN ? BCC_MIN : v);
        }
    }
}

static void daemon_loop(cfg_t *c, cfg_t *def)
{
    cv_params p;
    load_params(c, def, &p);
    long loop = param_num(c, def, "cv_loop_ms", 20, 60000, 2000);
    /* 校准前按单电芯换算：若实际是双电芯，限流只会偏松，不会误伤充电速度 */
    ctl_t k = { c, !cfg_get(c, "lock_votes", NULL) || cfg_get_int(c, "lock_votes", 1), 0, 50, 0 };
    cv_ctx x = { CV_IDLE, 0, 0, 0 };
    int offline = 0, was_active = 0;

    daemon_log("守护启动 UFCS=%ldmA PPS=%ldmA 恒压=%ldmV 判满=%ldmA", p.imax_ufcs, p.imax_pps, p.cv_vol, p.tc_full);
    session_release(&k);      /* 上次异常退出可能留下强制禁用 */

    while (!g_stop) {
        batt_status s;
        batt_read_status(&s);

        offline = s.usb_online == 1 ? 0 : offline + 1;
        if (offline >= 2 && x.st != CV_IDLE) {
            daemon_log("充电器断开，释放控制");
            if (k.forced) session_release(&k);
            limit_release(&k);
            x.st = CV_IDLE; was_active = 0;
        }
        if (offline) { nap_ms(loop); continue; }

        int active = s.session > 0 || s.session < 0;    /* 读不到会话状态时按在线处理 */
        if (x.st == CV_FULL) {
            if (s.soc >= 0 && s.soc <= p.tc_soc - 3) {
                daemon_log("电量回落到 %ld%%，重新允许快充", s.soc);
                session_release(&k);
                x.st = CV_IDLE; was_active = 0;
            } else if (s.session > 0) session_end(&k);   /* 适配器重新握手，再次结束 */
            nap_ms(loop);
            continue;
        }
        if (!active) {
            if (was_active) { daemon_log("快充会话结束"); limit_release(&k); }
            x.st = CV_IDLE; was_active = 0;
            nap_ms(loop);
            continue;
        }

        was_active = 1;
        cv_input in = { s.session == 2, s.vbat_now, s.curr_now < 0 ? -s.curr_now : s.curr_now,
                        s.soc, s.temp, BCC_MIN * k.factor };
        cv_state from = x.st;
        if (cv_step(&p, &x, &in))
            daemon_log("%s -> %s  vbat=%ldmV i=%ldmA soc=%ld%% t=%.1fC 限流=%ldmA",
                       cv_state_name(from), cv_state_name(x.st), in.vbat, in.ibat, in.soc,
                       in.temp / 10.0, x.target);
        if (x.st == CV_FULL) { session_end(&k); limit_release(&k); }
        else limit_apply(&k, x.target, in.pps);
        nap_ms(loop);
    }

    if (k.forced) session_release(&k);
    limit_release(&k);
    daemon_log("守护退出");
}

int batt_daemon(cfg_t *c, cfg_t *def, node_cand *nodes, int foreground)
{
    (void)nodes;
    if (!node_exists(BCC)) { err("找不到 %s，守护无法工作", BCC); return EX_ERR; }

    int pfd[2] = { -1, -1 };
    if (!foreground) {
        if (pipe(pfd) != 0) { err("创建管道失败"); return EX_ERR; }
        fflush(NULL);
        pid_t pid = fork();
        if (pid < 0) { err("创建进程失败"); return EX_ERR; }
        if (pid > 0) {      /* 父进程等子进程报告是否真的起来了 */
            char r = 0;
            close(pfd[1]);
            ssize_t n = read(pfd[0], &r, 1);
            close(pfd[0]);
            waitpid(pid, NULL, 0);
            if (n == 1 && r == 'K') { info("恒压守护已启动"); return EX_OK; }
            int old = batt_daemon_pid();
            if (old) err("守护已在运行 (pid %d)", old);
            else err("守护启动失败");
            return EX_ERR;
        }
        close(pfd[0]);
        setsid();
        if (fork() != 0) _exit(0);
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); if (nul > 2) close(nul); }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGHUP, SIG_IGN);

    int fd = daemon_lock();
    if (fd < 0) {
        if (foreground) { err("守护已在运行"); return EX_ERR; }
        _exit(1);
    }
    char t[32];
    int tn = snprintf(t, sizeof(t), "%d\n", (int)getpid());
    ssize_t ignored = ftruncate(fd, 0) == 0 ? write(fd, t, (size_t)tn) : 0;
    if (pfd[1] >= 0) { ignored = write(pfd[1], "K", 1); close(pfd[1]); }
    (void)ignored;

    daemon_loop(c, def);
    close(fd);
    if (!foreground) _exit(0);
    return EX_OK;
}
