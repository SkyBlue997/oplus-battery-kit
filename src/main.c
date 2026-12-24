/* obk - oplus battery kit
 * 命令分发
 */
#include <sys/file.h>
#include <fcntl.h>
#include <errno.h>
#include "common.h"
#include "fdt.h"
#include "dtbo.h"
#include "avb.h"
#include "crypto.h"
#include "profile.h"
#include "cfg.h"
#include "detect.h"
#include "base.h"
#include "batt.h"
#include <unistd.h>
#include <sys/stat.h>

/* 版本号由构建脚本从 module.prop 传入，保证两处一致 */
#ifndef OBK_VERSION
#define OBK_VERSION "dev"
#endif

static const char *g_device = NULL;
static const char *g_avb_override = NULL;

/* 把设备上读到的机型代号按 profiles/devices.map 映射到规则前缀 */
static char *map_device(const char *raw)
{
    if (!raw || !*raw) return xstrdup("");
    char *dir = obk_prof_dir();
    char *mp  = path_join(dir, "devices.map");
    free(dir);
    buf_t b;
    char *res = NULL;
    if (file_read(mp, &b) == 0) {
        buf_u8(&b, 0);
        char *s = (char *)b.data;
        while (s && *s && !res) {
            char *nl = strchr(s, '\n');
            if (nl) *nl = 0;
            char *L = str_trim(s);
            char *h = strchr(L, '#');
            if (h) { *h = 0; L = str_trim(L); }
            char *eq = strchr(L, '=');
            if (eq) {
                *eq = 0;
                if (str_eq(str_trim(L), raw)) res = xstrdup(str_trim(eq + 1));
            }
            s = nl ? nl + 1 : NULL;
        }
        buf_free(&b);
    }
    free(mp);
    return res ? res : xstrdup(raw);
}

static const char *device_code(void)
{
    static char *cached = NULL;
    if (cached) return cached;
    if (g_device && *g_device) { cached = map_device(g_device); return cached; }
    char *p = getprop("ro.product.vendor.name");
    if (!p) p = getprop("ro.product.name");
    cached = map_device(p ? p : "");
    free(p);
    return cached;
}

static char *build_fingerprint(void)
{
    char *p = getprop("ro.build.fingerprint");
    return p ? p : xstrdup("unknown");
}

static void usage(void)
{
    printf(
"obk %s - oplus battery kit\n"
"\n"
"用法: obk [全局选项] <组> <命令> [参数]\n"
"\n"
"全局选项:\n"
"  --json               结构化输出\n"
"  --verbose / --quiet\n"
"  --device <代号>      覆盖机型识别\n"
"  --dtbo <文件>        对文件操作而非分区\n"
"  --root <目录>        重定向数据根目录 (默认 /data/obk)\n"
"  --profiles <目录>    规则目录\n"
"  --backup-dir <目录>  救砖备份目录 (默认内置存储 obk_backup)\n"
"  --sysroot <目录>     /sys 与 /proc 的前缀，仅测试用\n"
"  --avb <模式>         覆盖 AVB 处理模式: graft | selfsign | raw\n"
"\n"
"avb    detect | cache [--stock <img>] | graft --in A --out B | sign --in A --out B\n"
"dtbo   list | unpack --dir D | selftest\n"
"dt     syms F | get F <节点> [属性]\n"
"prof   list | show <id> | apply [--dry-run] [--force] | revert\n"
"snap   create [--stock <img>] [--allow-dirty] | info\n"
"backup\n"
"cfg    get [key] | set k=v ... | unset k ... | defaults | migrate | reset\n"
"batt   status | proto <pps|ufcs|svooc> [on|off] | faketemp [on|off]\n"
"       lockvotes [on|off] | auth <ufcs|sec> | refresh\n"
"daemon start | run | stop | status\n"
"version\n", OBK_VERSION);
}

/* ------------------------------------------------------------ 载入 -- */

static int load_dtbo_image(buf_t *out)
{
    char *p = dtbo_partition();
    int rc = part_read(p, out);
    if (rc != 0) { err("读取 %s 失败", p); buf_init(out); }
    free(p);
    return rc;
}

static ruleset *load_rules(void)
{
    char *dir = obk_prof_dir();
    ruleset *rs = rules_load(dir, device_code());
    if (!rs) err("无法加载规则目录 %s", dir);
    free(dir);
    return rs;
}

/* 内容是不是原厂。规则加载不了时只看标记 */
static int image_dirty(const buf_t *img)
{
    dtbo_t *d = dtbo_parse(img->data, img->len);
    if (!d) return 0;
    char *dir = obk_prof_dir();
    ruleset *rs = rules_load(dir, device_code());
    free(dir);
    int r = prof_has_marker(d) || (rs && prof_looks_modified(rs, d, device_code()));
    rules_free(rs);
    dtbo_free(d);
    return r;
}

/* 强制段随其他改动一起生效；只有「全部还原」之后才整体停用，直到下一次应用 */
static int section_enabled(cfg_t *c, rule_sec *s)
{
    if (s->force) return !cfg_get_int(c, "reverted", 0);
    if (cfg_get(c, s->id, NULL)) return cfg_get_int(c, s->id, 0) != 0;
    return s->def && (str_eq(s->def, "on") || str_eq(s->def, "1"));
}

/* ============================================================== avb -- */

static int cmd_avb(int argc, char **argv)
{
    if (argc < 1) { usage(); return EX_USAGE; }

    if (str_eq(argv[0], "detect")) {
        buf_t img;
        int have = load_dtbo_image(&img) == 0;
        detect_t d;
        detect_run(have ? img.data : NULL, have ? img.len : 0, have ? image_dirty(&img) : 0, &d);
        if (g_json) {
            buf_t b; buf_init(&b);
            detect_json(&d, &b);
            fwrite(b.data, 1, b.len, stdout);
            buf_free(&b);
        } else {
            printf("AVB 校验    : %s\n", d.verification == TRI_YES ? "开启" :
                                         d.verification == TRI_NO ? "已关闭" : "未知");
            printf("dm-verity   : %s\n", d.verity == TRI_YES ? "开启" :
                                         d.verity == TRI_NO ? "已关闭" : "未知");
            printf("dtbo 形态   : %s\n", avb_form_name(d.dtbo_form));
            printf("dtbo 内容   : %s\n", d.snapshot_dirty ? "已被改动过" : "原厂");
            printf("引导状态    : %s\n", d.bl_state);
            printf("处理模式    : %s%s\n", mode_name(d.mode),
                   d.mode_locked ? " (自动判定)" : "");
            if (d.note && *d.note) printf("说明: %s\n", d.note);
            if (d.block_reason) printf("拒绝原因: %s\n", d.block_reason);
        }
        int rc = d.block_reason ? EX_CHECK_HARD : EX_OK;
        detect_free(&d);
        buf_free(&img);
        return rc;
    }

    if (str_eq(argv[0], "cache")) {
        const char *stock = NULL;
        for (int i = 1; i < argc - 1; i++)
            if (str_eq(argv[i], "--stock")) stock = argv[i + 1];
        buf_t src;
        if (stock ? file_read(stock, &src) != 0 : load_dtbo_image(&src) != 0) {
            if (stock) err("读取 %s 失败", stock);
            return EX_ERR;
        }
        char *fp = build_fingerprint(), *part = dtbo_partition();
        int rc = base_cache_avb(&src, stock ? stock : part, fp);
        free(fp); free(part);
        buf_free(&src);
        return rc;
    }

    if (str_eq(argv[0], "graft") || str_eq(argv[0], "sign")) {
        const char *in = NULL, *out = NULL;
        long psz = 0;
        for (int i = 1; i < argc - 1; i++) {
            if (str_eq(argv[i], "--in"))  in  = argv[i + 1];
            if (str_eq(argv[i], "--out")) out = argv[i + 1];
            if (str_eq(argv[i], "--partition-size")) psz = atol(argv[i + 1]);
        }
        if (!in || !out) { err("需要 --in 与 --out"); return EX_USAGE; }
        if (psz <= 0) {
            char *dir = obk_avb_dir(), *lp = path_join(dir, "layout.conf");
            buf_t lc;
            if (file_read(lp, &lc) == 0) {
                buf_u8(&lc, 0);
                char *q = strstr((char *)lc.data, "partition_size=");
                if (q) psz = atol(q + 15);
                buf_free(&lc);
            }
            free(lp); free(dir);
        }
        if (psz <= 0) { err("需要 --partition-size 或先执行 avb cache"); return EX_USAGE; }
        buf_t data, final;
        if (file_read(in, &data) != 0) { err("读取 %s 失败", in); return EX_ERR; }
        int rc = image_compose(str_eq(argv[0], "graft") ? MODE_GRAFT : MODE_SELFSIGN,
                               &data, (size_t)psz, &final);
        if (rc == EX_OK) {
            if (file_write(out, final.data, final.len) != 0) { err("写出失败"); rc = EX_ERR; }
            else info("已写出 %s (%zu 字节)", out, final.len);
        }
        buf_free(&final);
        buf_free(&data);
        return rc;
    }

    err("未知 avb 子命令 %s", argv[0]);
    return EX_USAGE;
}

/* ============================================================= dtbo -- */

static int cmd_dtbo(int argc, char **argv)
{
    if (argc < 1) { usage(); return EX_USAGE; }

    buf_t img;
    if (load_dtbo_image(&img) != 0) return EX_ERR;

    if (str_eq(argv[0], "selftest")) {
        char *detail = NULL;
        int st = dtbo_selftest(img.data, img.len, &detail);
        if (g_json)
            printf("{\"result\":%d,\"detail\":\"%s\"}\n", st, detail ? detail : "");
        else
            printf("%s: %s\n", st < 0 ? "校验失败" : "校验通过", detail ? detail : "");
        free(detail);
        buf_free(&img);
        return st < 0 ? EX_CHECK_HARD : EX_OK;
    }

    if (str_eq(argv[0], "list")) {
        dtbo_t *d = dtbo_parse(img.data, img.len);
        if (!d) { err("解析失败"); buf_free(&img); return EX_ERR; }
        if (g_json) {
            printf("{\"page_size\":%u,\"entries\":[", d->page_size);
            for (int i = 0; i < d->n; i++)
                printf("%s{\"index\":%d,\"size\":%zu,\"id\":%u,\"rev\":%u}",
                       i ? "," : "", i, d->ent[i].len, d->ent[i].id, d->ent[i].rev);
            printf("]}\n");
        } else {
            printf("条目 %d  page_size %u\n", d->n, d->page_size);
            for (int i = 0; i < d->n; i++) {
                fdt_t *f = dtbo_fdt(d, i);
                const char *sym = f ? fdt_symbol(f, "oplus_mms_gauge") : NULL;
                printf("  [%2d] %8zu 字节  id=0x%x rev=0x%x  %s\n",
                       i, d->ent[i].len, d->ent[i].id, d->ent[i].rev,
                       sym ? "含 oplus_mms_gauge" : "");
            }
        }
        dtbo_free(d);
        buf_free(&img);
        return EX_OK;
    }

    if (str_eq(argv[0], "unpack")) {
        const char *dir = NULL;
        for (int i = 1; i < argc - 1; i++)
            if (str_eq(argv[i], "--dir")) dir = argv[i + 1];
        if (!dir) { err("需要 --dir"); buf_free(&img); return EX_USAGE; }
        dtbo_t *d = dtbo_parse(img.data, img.len);
        if (!d) { err("解析失败"); buf_free(&img); return EX_ERR; }
        mkdir_p(dir);
        for (int i = 0; i < d->n; i++) {
            char fn[64];
            snprintf(fn, sizeof(fn), "dtb.%d", i);
            char *p = path_join(dir, fn);
            file_write(p, d->ent[i].blob, d->ent[i].len);
            free(p);
        }
        info("已导出 %d 个条目到 %s", d->n, dir);
        dtbo_free(d);
        buf_free(&img);
        return EX_OK;
    }

    err("未知 dtbo 子命令 %s", argv[0]);
    buf_free(&img);
    return EX_USAGE;
}

/* =============================================================== dt -- */

static int cmd_dt(int argc, char **argv)
{
    if (argc < 2) { usage(); return EX_USAGE; }
    buf_t b;
    if (file_read(argv[1], &b) != 0) { err("读取 %s 失败", argv[1]); return EX_ERR; }
    fdt_t *f = fdt_parse(b.data, b.len);
    if (!f) { err("不是有效的 FDT"); buf_free(&b); return EX_ERR; }
    int rc = EX_OK;

    if (str_eq(argv[0], "syms")) {
        fdt_node *s = fdt_child(f->root, "__symbols__");
        if (!s) { printf("(无 __symbols__)\n"); }
        else for (fdt_prop *p = s->props; p; p = p->next)
            printf("%-32s %s\n", p->name, (const char *)p->data);
    } else if (str_eq(argv[0], "get") && argc >= 3) {
        fdt_node *n = fdt_find(f, argv[2]);
        if (!n) { err("找不到节点 %s", argv[2]); rc = EX_ERR; }
        else if (argc >= 4) {
            fdt_prop *p = fdt_getprop(n, argv[3]);
            if (!p) { err("找不到属性 %s", argv[3]); rc = EX_ERR; }
            else {
                char *t = fdt_prop_is_cells(p) ? fdt_prop_fmt_cells(p) : fdt_prop_fmt_str(p);
                printf("%s\n", t);
                free(t);
            }
        } else {
            for (fdt_node *c = n->children; c; c = c->next) printf("%s/\n", c->name);
            for (fdt_prop *p = n->props; p; p = p->next) printf("%s\n", p->name);
        }
    } else {
        err("未知 dt 子命令");
        rc = EX_USAGE;
    }
    fdt_free(f);
    buf_free(&b);
    return rc;
}

/* ============================================================= prof -- */

static void put_json(const char *key, const char *val)
{
    buf_t b; buf_init(&b);
    buf_printf(&b, ",\"%s\":", key);
    json_escape(&b, val);
    fwrite(b.data, 1, b.len, stdout);
    buf_free(&b);
}

static void print_section(rule_sec *s, cfg_t *c, dtbo_t *d, int first)
{
    int en = section_enabled(c, s);
    sec_state st = d && !s->runtime ? prof_section_state(s, d) : SEC_INACTIVE;
    int act = st == SEC_ACTIVE, sup = st != SEC_ABSENT;
    /* 待写入：想要的状态与分区实际内容不一致。只看配置会漏掉「开着但还没写」的情况 */
    int pend = !s->runtime && d && sup && en != act;
    if (g_json) {
        printf("%s{\"id\":\"%s\"", first ? "" : ",", s->id);
        put_json("title", s->title ? s->title : s->id);
        put_json("warn", s->warn);
        put_json("suggest", s->suggest);
        put_json("default", s->def);
        printf(",\"force\":%s,\"runtime\":%s,\"supported\":%s,\"enabled\":%s,"
               "\"active\":%s,\"pending\":%s}",
               s->force ? "true" : "false", s->runtime ? "true" : "false", sup ? "true" : "false",
               en ? "true" : "false", act ? "true" : "false", pend ? "true" : "false");
    } else {
        printf("  %-14s %-4s %-8s %-8s %s\n", s->id,
               s->force ? (en ? "必需" : "停用") : en ? "开" : "关",
               s->runtime ? "-" : !sup ? "不适用" : act ? "已写入" : pend ? "待写入" : "未写入",
               s->runtime ? "运行时" : "dtbo", s->title ? s->title : "");
    }
}

/* 当前系统版本的快照来源，没有返回 none */
static char *baseline_source(void)
{
    char *fp = build_fingerprint(), *sp = obk_snap_path(fp);
    snapshot *s = snap_load(sp);
    char *r = xstrdup(s ? s->source : "none");
    snap_free(s); free(sp); free(fp);
    return r;
}

static int pick_mode(detect_t *det)
{
    if (!g_avb_override) return 0;
    avb_mode m = str_eq(g_avb_override, "graft")    ? MODE_GRAFT :
                 str_eq(g_avb_override, "selfsign") ? MODE_SELFSIGN :
                 str_eq(g_avb_override, "raw")      ? MODE_RAW : MODE_BLOCKED;
    if (m == MODE_BLOCKED) { err("未知 AVB 模式 %s", g_avb_override); return -1; }
    if (det->mode_locked && m != det->mode)
        warn("探测建议使用 %s，已按要求改用 %s", mode_name(det->mode), g_avb_override);
    det->mode = m;
    free(det->block_reason);
    det->block_reason = NULL;
    return 0;
}

/* 打包、套上 AVB、二次解析、写入。d 是内存中的最终内容 */
static int build_and_write(base_t *b, dtbo_t *d, avb_mode mode, int dry)
{
    buf_t packed, final;
    buf_init(&packed); buf_init(&final);
    int rc = EX_ERR;
    if (dtbo_pack(d, &packed) != 0) err("重新打包失败");
    else if (mode != MODE_RAW && (rc = base_ensure_avb(b)) != EX_OK) err("AVB 参数不可用");
    else rc = image_compose(mode, &packed, b->img.len, &final);
    if (rc == EX_OK && image_recheck(&final, d) != 0) {
        err("组装后的镜像重新解析不一致，拒绝写入");
        rc = EX_CHECK_HARD;
    }
    if (rc == EX_OK) {
        info("打包结果 %zu 字节 / 分区 %zu 字节，二次解析一致", packed.len, b->img.len);
        if (dry) info("试运行：未写入分区");
        else rc = image_commit(b, &final);
    }
    buf_free(&packed); buf_free(&final);
    return rc;
}

static int do_apply(int dry, int force)
{
    base_t b;
    int rc = base_open(&b, device_code());
    if (rc != EX_OK) return rc;

    detect_t det;
    snapshot *snap = NULL;
    dtbo_t *d = NULL;
    cfg_t *c = cfg_load();
    buf_t log; buf_init(&log);
    int nsec = 0, nfail = 0;

    detect_run(b.img.data, b.img.len, b.dirty, &det);
    if (pick_mode(&det) != 0) { rc = EX_USAGE; goto out; }
    if (det.block_reason && !force) { err("%s", det.block_reason); rc = EX_CHECK_HARD; goto out; }

    /* 1. 空转往返，硬门禁 */
    {
        char *detail = NULL;
        int st = dtbo_selftest(b.img.data, b.img.len, &detail);
        info("空转往返: %s", detail ? detail : "");
        free(detail);
        if (st < 0 && !force) { err("DTBO 空转往返校验未通过，拒绝写入"); rc = EX_CHECK_HARD; goto out; }
    }

    /* 2. 原厂基线。系统更新后会在这里自动重建 */
    if ((rc = base_need_snapshot(&b, &snap)) != EX_OK) goto out;
    d = dtbo_parse(b.img.data, b.img.len);
    {
        int n = prof_restore_baseline(snap, d);
        if (n < 0) { err("原厂快照与当前分区的条目对不上"); rc = EX_NO_SNAP; goto out; }
        prof_strip_marker(d);
        info("基线还原: 回写 %d 处", n);
    }

    /* 3. 应用启用的段。用户重新应用即视为结束「已还原」状态 */
    cfg_del(c, "reverted");
    for (rule_sec *s = b.rs->secs; s; s = s->next) {
        if (s->runtime || !rules_applies(s, b.dev) || !section_enabled(c, s)) continue;
        if (prof_section_state(s, d) == SEC_ABSENT) {
            buf_printf(&log, "  %s: 本机没有对应节点，已跳过\n", s->id);
            continue;
        }
        if (prof_apply_section(s, d, &log) < 0) {
            nfail++;
            err("「%s」应用失败，可关闭该功能后重试", s->title ? s->title : s->id);
        } else if (prof_verify_section(s, d, &log) != 0) {
            nfail++;
            err("「%s」读回校验不通过", s->title ? s->title : s->id);
        } else nsec++;
    }
    while (log.len && log.data[log.len - 1] == '\n') log.len--;
    if (log.len) { buf_u8(&log, 0); info("%s", (char *)log.data); }
    if (nfail && !force) {
        err("有 %d 项功能未通过，分区没有改动", nfail);
        rc = EX_CHECK_HARD;
        goto out;
    }
    prof_add_marker(d);

    /* 4. 写之前确保当前系统版本有一份救砖备份 */
    if (!dry && base_backup(&b, NULL) != EX_OK && !str_eq(snap->source, "dirty") && !force) {
        err("没有可用的救砖备份，拒绝写入。请确认内置存储已解锁且剩余空间充足");
        rc = EX_ERR;
        goto out;
    }

    rc = build_and_write(&b, d, det.mode, dry);
    if (rc == EX_OK) {
        info("已应用 %d 个功能段", nsec);
        if (!dry) cfg_save(c);
    }
out:
    buf_free(&log);
    cfg_free(c);
    snap_free(snap);
    if (d) dtbo_free(d);
    detect_free(&det);
    base_close(&b);
    return rc;
}

/* 整个分区回到原厂内容，并停掉所有运行时改动 */
static int do_revert(void)
{
    base_t b;
    int rc = base_open(&b, device_code());
    if (rc != EX_OK) return rc;

    if (!b.dirty) info("dtbo 已经是原厂内容");
    else {
        buf_t img; buf_init(&img);
        char *bp = base_find_backup(&b, &img);
        int exact = bp && !strstr(bp, "_rebuilt");
        if (exact) {
            info("使用备份原样写回");
            rc = image_commit(&b, &img);
        } else {
            detect_t det;
            snapshot *snap = NULL;
            detect_run(b.img.data, b.img.len, b.dirty, &det);
            if (pick_mode(&det) != 0) rc = EX_USAGE;
            else if (det.block_reason) { err("%s", det.block_reason); rc = EX_CHECK_HARD; }
            else if ((rc = base_need_snapshot(&b, &snap)) == EX_OK) {
                dtbo_t *d = dtbo_parse(b.img.data, b.img.len);
                int n = prof_restore_baseline(snap, d);
                if (n < 0) { err("原厂快照与当前分区的条目对不上"); rc = EX_NO_SNAP; }
                else {
                    prof_strip_marker(d);
                    info("由快照还原: 回写 %d 处", n);
                    if (str_eq(snap->source, "dirty"))
                        warn("安装时分区已被改过，只能还原到安装前的状态");
                    rc = build_and_write(&b, d, det.mode, 0);
                }
                dtbo_free(d);
            }
            snap_free(snap);
            detect_free(&det);
        }
        free(bp);
        buf_free(&img);
    }

    if (rc == EX_OK) {
        cfg_t *c = cfg_load();
        /* 协议开关的原厂状态是全部允许，置 0 会关掉快充 */
        for (rule_sec *s = b.rs->secs; s; s = s->next)
            if (!s->force) cfg_set_int(c, s->id, str_startswith(s->id, "proto_") ? 1 : 0);
        cfg_set_int(c, "reverted", 1);
        if (cfg_save(c) != 0) { err("保存配置失败"); rc = EX_ERR; }
        cfg_free(c);

        batt_daemon_stop();
        batt_lockvotes(0);
        if (batt_faketemp_get() == 1) batt_faketemp_set(0, 0);
        char *dir = obk_prof_dir();
        node_cand *nodes = nodes_load(dir);
        free(dir);
        static const char *k[] = { "proto_pps", "proto_ufcs", "proto_svooc", NULL };
        for (int i = 0; k[i]; i++) batt_switch_set(nodes, k[i], 1);
        nodes_free(nodes);
        if (rc == EX_OK) info("已还原为原厂，重启后生效");
    }
    base_close(&b);
    return rc;
}

static int cmd_prof(int argc, char **argv)
{
    if (argc < 1) { usage(); return EX_USAGE; }

    if (str_eq(argv[0], "apply")) {
        int dry = 0, force = 0;
        for (int i = 1; i < argc; i++) {
            if (str_eq(argv[i], "--dry-run")) dry = 1;
            if (str_eq(argv[i], "--force"))   force = 1;
        }
        return do_apply(dry, force);
    }
    if (str_eq(argv[0], "revert")) return do_revert();

    ruleset *rs = load_rules();
    if (!rs) return EX_ERR;
    cfg_t *c = cfg_load();
    buf_t img;
    dtbo_t *d = NULL;
    if (load_dtbo_image(&img) == 0) d = dtbo_parse(img.data, img.len);
    int rc = EX_OK;

    if (str_eq(argv[0], "list")) {
        const char *dev = device_code();
        if (g_json) {
            int dirty = d && (prof_has_marker(d) || prof_looks_modified(rs, d, dev));
            char *src = baseline_source();
            printf("{\"device\":\"%s\",\"readable\":%s,\"stock\":%s,\"baseline\":\"%s\","
                   "\"reverted\":%s,\"sections\":[", dev, d ? "true" : "false",
                   d && !dirty ? "true" : "false", src,
                   cfg_get_int(c, "reverted", 0) ? "true" : "false");
            free(src);
        } else printf("机型 %s\n", dev);
        int first = 1;
        for (rule_sec *s = rs->secs; s; s = s->next) {
            if (!rules_applies(s, dev)) continue;
            print_section(s, c, d, first);
            first = 0;
        }
        if (g_json) printf("]}\n");
    } else if (str_eq(argv[0], "show") && argc >= 2) {
        rule_sec *s = rules_find(rs, argv[1]);
        if (!s) { err("没有段 %s", argv[1]); rc = EX_ERR; }
        else {
            sec_state st = d && !s->runtime ? prof_section_state(s, d) : SEC_INACTIVE;
            printf("id        %s\n", s->id);
            printf("标题      %s\n", s->title ? s->title : "");
            printf("说明      %s\n", s->desc ? s->desc : "");
            printf("默认      %s\n", s->def ? s->def : "off");
            printf("强制      %s\n", s->force ? "是" : "否");
            printf("类型      %s\n", s->runtime ? "运行时" : "dtbo");
            printf("适用机型  %s\n", s->devices ? s->devices : "全部");
            if (s->warn)    printf("警告      %s\n", s->warn);
            if (s->suggest) printf("建议同时  %s\n", s->suggest);
            printf("当前开关  %s\n", section_enabled(c, s) ? "开" : "关");
            if (d && !s->runtime)
                printf("当前状态  %s\n", st == SEC_ACTIVE ? "已写入" : st == SEC_ABSENT ? "不适用" : "未写入");
        }
    } else {
        err("未知 prof 子命令");
        rc = EX_USAGE;
    }

    if (d) dtbo_free(d);
    buf_free(&img);
    cfg_free(c);
    rules_free(rs);
    return rc;
}

/* ====================================================== snap / backup -- */

static int cmd_snap(int argc, char **argv)
{
    if (argc < 1) { usage(); return EX_USAGE; }

    if (str_eq(argv[0], "create")) {
        const char *stock = NULL;
        int allow = 0;
        for (int i = 1; i < argc; i++) {
            if (str_eq(argv[i], "--stock") && i + 1 < argc) stock = argv[++i];
            else if (str_eq(argv[i], "--allow-dirty")) allow = 1;
        }
        base_t b;
        int rc = base_open(&b, device_code());
        if (rc != EX_OK) return rc;
        rc = base_snapshot(&b, stock, allow);
        base_close(&b);
        return rc;
    }

    if (str_eq(argv[0], "info")) {
        char *fp = build_fingerprint(), *sp = obk_snap_path(fp);
        snapshot *s = snap_load(sp);
        free(sp); free(fp);
        if (!s) { err("当前系统版本没有快照"); return EX_NO_SNAP; }
        int props = 0, trees = 0;
        for (snap_item *it = s->items; it; it = it->next)
            it->is_tree ? trees++ : props++;
        if (g_json)
            printf("{\"device\":\"%s\",\"source\":\"%s\",\"partsize\":%llu,"
                   "\"entries\":%d,\"props\":%d,\"trees\":%d}\n",
                   s->device, s->source, (unsigned long long)s->partsize, s->entries, props, trees);
        else
            printf("机型      %s\n来源      %s\n分区大小  %llu\n条目数    %d\n属性快照  %d\n子树快照  %d\n",
                   s->device, s->source, (unsigned long long)s->partsize, s->entries, props, trees);
        snap_free(s);
        return EX_OK;
    }

    err("未知 snap 子命令 %s", argv[0]);
    return EX_USAGE;
}

static int cmd_backup(void)
{
    base_t b;
    int rc = base_open(&b, device_code());
    if (rc != EX_OK) return rc;
    char *p = NULL;
    rc = base_backup(&b, &p);
    if (rc == EX_OK) printf("%s\n", p);
    free(p);
    base_close(&b);
    return rc;
}

/* ============================================================== cfg -- */

static void print_cfg(cfg_t *c)
{
    if (!g_json) {
        for (cfg_item *i = c->items; i; i = i->next) printf("%s=%s\n", i->key, i->val);
        return;
    }
    buf_t b; buf_init(&b);
    for (cfg_item *i = c->items; i; i = i->next) {
        buf_printf(&b, "%s", i == c->items ? "{" : ",");
        json_escape(&b, i->key);
        buf_u8(&b, ':');
        json_escape(&b, i->val);
    }
    printf("%.*s%s}\n", (int)b.len, b.data ? (char *)b.data : "", c->items ? "" : "{");
    buf_free(&b);
}

static int cmd_cfg(int argc, char **argv)
{
    cfg_t *c = cfg_load();
    int rc = EX_OK;
    if (argc >= 1 && str_eq(argv[0], "set")) {
        for (int i = 1; i < argc; i++) {
            char *eq = strchr(argv[i], '=');
            if (!eq) continue;
            *eq = 0;
            cfg_set(c, argv[i], eq + 1);
            *eq = '=';
        }
        rc = cfg_save(c) == 0 ? EX_OK : EX_ERR;
    } else if (argc >= 1 && str_eq(argv[0], "unset")) {
        for (int i = 1; i < argc; i++) cfg_del(c, argv[i]);
        rc = cfg_save(c) == 0 ? EX_OK : EX_ERR;
    } else if (argc >= 1 && str_eq(argv[0], "reset")) {
        while (c->items) cfg_del(c, c->items->key);
        cfg_migrate(c);          /* 空配置也标上格式版本，下次安装不再当成旧配置 */
        rc = cfg_save(c) == 0 ? EX_OK : EX_ERR;
    } else if (argc >= 1 && str_eq(argv[0], "migrate")) {
        int off = !cfg_get_int(c, "proto_pps", 1) || !cfg_get_int(c, "proto_ufcs", 1) ||
                  !cfg_get_int(c, "proto_svooc", 1);
        int n = cfg_migrate(c);
        if (n) info("已整理旧版本的配置 %d 项%s", n, off ? "，协议开关恢复为开启" : "");
        rc = cfg_save(c) == 0 ? EX_OK : EX_ERR;
    } else if (argc >= 1 && str_eq(argv[0], "defaults")) {
        cfg_t *d = cfg_defaults(device_code());
        print_cfg(d);
        cfg_free(d);
    } else if (argc >= 2) printf("%s\n", cfg_get(c, argv[1], ""));
    else print_cfg(c);
    cfg_free(c);
    return rc;
}

/* ============================================================= batt -- */

static int cmd_batt(int argc, char **argv)
{
    if (argc < 1) { usage(); return EX_USAGE; }
    char *pdir = obk_prof_dir();
    node_cand *nodes = nodes_load(pdir);
    free(pdir);
    int rc = EX_OK;

    if (str_eq(argv[0], "status")) {
        batt_status s;
        batt_read_status(&s);
        if (g_json) {
            buf_t b; buf_init(&b);
            batt_status_json(&s, &b);
            fwrite(b.data, 1, b.len, stdout);
            buf_free(&b);
        } else {
            printf("电量      %ld%% (真实 %ld%%)\n", s.soc, s.real_soc);
            printf("电压      %ld mV\n", s.vbat_now);
            printf("电流      %ld mA\n", s.curr_now);
            printf("温度      %.1f C\n", s.temp / 10.0);
            printf("关机电压  %ld mV\n", s.vbat_uv);
            printf("FCC       %ld mAh\n", s.fcc);
            printf("剩余容量  %ld mAh\n", s.rm);
            printf("循环次数  %ld\n", s.cc);
            printf("健康度    %ld\n", s.soh);
            printf("深放计数  %ld\n", s.deep_dischg);
            printf("电池型号  %s\n", s.batt_type);
            if (s.session > 0) printf("快充会话  %s，限流 %ld mA (%s)\n",
                                      s.session == 2 ? "PPS" : "UFCS", s.limit_ma, s.limit_by);
        }
    } else if (str_eq(argv[0], "proto") && argc >= 2) {
        char key[32];
        snprintf(key, sizeof(key), "proto_%s", argv[1]);
        if (argc >= 3) {
            int on = str_eq(argv[2], "on") || str_eq(argv[2], "1");
            if (batt_switch_set(nodes, key, on) != 0) {
                err("%s 没有可用的控制节点，或写入未生效，可在 profiles/nodes.conf 中补充", argv[1]);
                rc = EX_ERR;
            } else info("%s 已%s，重插充电器生效", argv[1], on ? "开启" : "关闭");
        } else {
            int v = batt_switch_get(nodes, key);
            printf("%s\n", v == 1 ? "on" : v == 0 ? "off" : "unknown");
        }
    } else if (str_eq(argv[0], "faketemp")) {
        if (argc >= 2) {
            cfg_t *c = cfg_load();
            int milli = cfg_get_int(c, "fake_temp_milli_c", 36000);
            cfg_free(c);
            int on = str_eq(argv[1], "on") || str_eq(argv[1], "1");
            if (batt_faketemp_set(on, milli) != 0) { err("温度伪装设置失败"); rc = EX_ERR; }
            else info("温度伪装已%s", on ? "开启" : "关闭");
        } else {
            int v = batt_faketemp_get();
            printf("%s\n", v == 1 ? "on" : v == 0 ? "off" : "unknown");
        }
    } else if (str_eq(argv[0], "lockvotes")) {
        int on = argc < 2 || str_eq(argv[1], "on") || str_eq(argv[1], "1");
        if (batt_lockvotes(on) != 0) { err("充电限流节点不可用"); rc = EX_ERR; }
        else info("系统充电限流%s", on ? "已解除并锁定" : "已交还系统");
    } else if (str_eq(argv[0], "auth") && argc >= 2) {
        if (batt_auth(argv[1]) != 0) { err("%s 认证下发失败", argv[1]); rc = EX_ERR; }
        else info("%s 认证数据已写入", argv[1]);
    } else if (str_eq(argv[0], "refresh")) {
        if (batt_refresh_deep_dischg() != 0) { err("深放计数刷新失败"); rc = EX_ERR; }
        else info("深放计数已刷新");
    } else {
        err("未知 batt 子命令");
        rc = EX_USAGE;
    }
    nodes_free(nodes);
    return rc;
}

/* =========================================================== daemon -- */

static int cmd_daemon(int argc, char **argv)
{
    const char *sub = argc >= 1 ? argv[0] : "";
    if (str_eq(sub, "start") || str_eq(sub, "run")) {
        cfg_t *c = cfg_load(), *def = cfg_defaults(device_code());
        char *pdir = obk_prof_dir();
        node_cand *nodes = nodes_load(pdir);
        free(pdir);
        int rc = batt_daemon(c, def, nodes, str_eq(sub, "run"));
        nodes_free(nodes);
        cfg_free(c); cfg_free(def);
        return rc;
    }
    if (str_eq(sub, "stop")) {
        if (!batt_daemon_pid()) { info("守护未在运行"); return EX_OK; }
        if (batt_daemon_stop() != 0) { err("停止守护失败"); return EX_ERR; }
        info("守护已停止");
        return EX_OK;
    }
    if (str_eq(sub, "status")) {
        int pid = batt_daemon_pid();
        char *p = obk_path("daemon.log");
        if (g_json)
            printf("{\"running\":%s,\"pid\":%d,\"log\":\"%s\",\"log_size\":%ld}\n",
                   pid ? "true" : "false", pid, p, file_size(p));
        else if (pid) printf("守护运行中 pid %d\n日志 %s\n", pid, p);
        else printf("守护未运行\n日志 %s\n", p);
        free(p);
        return EX_OK;
    }
    usage();
    return EX_USAGE;
}

/* ============================================================= main -- */

/* 会改动配置、快照、备份或分区的命令互斥执行。界面连点、安装与开机脚本撞在一起时，
   不能让两个进程交错写配置，更不能同时写分区。锁随进程结束自动释放。 */
static int changes_state(const char *grp, const char *sub)
{
    if (str_eq(grp, "backup")) return 1;
    if (str_eq(grp, "prof"))   return str_eq(sub, "apply") || str_eq(sub, "revert");
    if (str_eq(grp, "snap"))   return str_eq(sub, "create");
    if (str_eq(grp, "avb"))    return str_eq(sub, "cache");
    if (str_eq(grp, "cfg"))    return str_eq(sub, "set") || str_eq(sub, "unset") ||
                                      str_eq(sub, "reset") || str_eq(sub, "migrate");
    return 0;
}

static int lock_state(void)
{
    mkdir_p(g_root);
    char *p = obk_path("lock");
    int fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    free(p);
    if (fd < 0) return 0;               /* 目录不可写时，后面的写入会自己报错 */
    for (int i = 0; flock(fd, LOCK_EX | LOCK_NB) != 0; i++) {
        if (errno != EWOULDBLOCK && errno != EINTR) return 0;
        if (i >= 600) { err("另一个操作一直没有结束，请稍后再试"); return -1; }
        usleep(100000);
    }
    return 0;                           /* 不关闭 fd，持有到进程结束 */
}

int main(int argc, char **argv)
{
    int i = 1;
    while (i < argc && str_startswith(argv[i], "--")) {
        if      (str_eq(argv[i], "--json"))    g_json = 1;
        else if (str_eq(argv[i], "--verbose")) g_verbose = 1;
        else if (str_eq(argv[i], "--quiet"))   g_quiet = 1;
        else if (str_eq(argv[i], "--device")   && i + 1 < argc) g_device = argv[++i];
        else if (str_eq(argv[i], "--dtbo")     && i + 1 < argc) g_dtbo_path = argv[++i];
        else if (str_eq(argv[i], "--root")     && i + 1 < argc) g_root = argv[++i];
        else if (str_eq(argv[i], "--profiles") && i + 1 < argc) g_profdir = argv[++i];
        else if (str_eq(argv[i], "--avb")      && i + 1 < argc) g_avb_override = argv[++i];
        else if (str_eq(argv[i], "--backup-dir") && i + 1 < argc) g_bakdir = argv[++i];
        else if (str_eq(argv[i], "--sysroot")  && i + 1 < argc) g_sysroot = argv[++i];
        else { err("未知选项 %s", argv[i]); return EX_USAGE; }
        i++;
    }
    if (i >= argc) { usage(); return EX_USAGE; }

    const char *grp = argv[i++];
    int rest = argc - i;
    char **rv = argv + i;

    if (changes_state(grp, rest > 0 ? rv[0] : "") && lock_state() != 0) return EX_ERR;

    if (str_eq(grp, "avb"))         return cmd_avb(rest, rv);
    if (str_eq(grp, "dtbo"))        return cmd_dtbo(rest, rv);
    if (str_eq(grp, "dt"))          return cmd_dt(rest, rv);
    if (str_eq(grp, "prof"))        return cmd_prof(rest, rv);
    if (str_eq(grp, "snap"))        return cmd_snap(rest, rv);
    if (str_eq(grp, "backup"))      return cmd_backup();
    if (str_eq(grp, "cfg"))         return cmd_cfg(rest, rv);
    if (str_eq(grp, "batt"))        return cmd_batt(rest, rv);
    if (str_eq(grp, "daemon"))      return cmd_daemon(rest, rv);
    if (str_eq(grp, "version"))     { printf("obk %s\n", OBK_VERSION); return EX_OK; }
    if (str_eq(grp, "help") || str_eq(grp, "--help")) { usage(); return EX_OK; }

    err("未知命令组 %s", grp);
    usage();
    return EX_USAGE;
}
