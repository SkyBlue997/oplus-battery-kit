#include "base.h"
#include "avb.h"
#include "cfg.h"
#include "crypto.h"
#include <dirent.h>
#include <unistd.h>

/* ------------------------------------------------------------ 小工具 -- */

static void md5_str(const void *p, size_t n, char out[33])
{
    uint8_t h[16];
    md5(p, n, h);
    md5_hex(h, out);
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static int ends_with(const char *s, const char *sfx)
{
    size_t a = strlen(s), b = strlen(sfx);
    return a >= b && strcmp(s + a - b, sfx) == 0;
}

/* 取 key=value 文本里的值，需 free */
static char *conf_get(const char *path, const char *key)
{
    buf_t b;
    if (file_read(path, &b) != 0) return NULL;
    buf_u8(&b, 0);
    char *ret = NULL;
    size_t kl = strlen(key);
    for (char *s = (char *)b.data; s && *s; ) {
        char *nl = strchr(s, '\n');
        if (nl) *nl = 0;
        if (strncmp(s, key, kl) == 0 && s[kl] == '=') { ret = xstrdup(str_trim(s + kl + 1)); break; }
        s = nl ? nl + 1 : NULL;
    }
    buf_free(&b);
    return ret;
}

static char *bak_dir(void)
{
    if (g_bakdir && *g_bakdir) return xstrdup(g_bakdir);
    static const char *roots[] = { "/sdcard", "/storage/emulated/0", "/data/media/0", NULL };
    for (int i = 0; roots[i]; i++)
        if (file_exists(roots[i])) return path_join(roots[i], "obk_backup");
    return xstrdup("/sdcard/obk_backup");
}

/* -------------------------------------------------------------- 打开 -- */

int base_open(base_t *b, const char *dev)
{
    memset(b, 0, sizeof(*b));
    if (!dev || !*dev) { err("无法识别机型"); return EX_UNSUPPORTED; }
    b->dev = dev;
    char *dir = obk_prof_dir();
    b->rs = rules_load(dir, dev);
    if (!b->rs) err("无法加载规则目录 %s", dir);
    free(dir);
    if (!b->rs) return EX_ERR;

    b->part = dtbo_partition();
    if (part_read(b->part, &b->img) != 0) {
        err("读取 %s 失败", b->part);
        base_close(b);
        return EX_ERR;
    }
    b->fp = getprop("ro.build.fingerprint");
    if (!b->fp) b->fp = xstrdup("unknown");
    b->slot = getprop("ro.boot.slot_suffix");
    if (!b->slot) b->slot = cmdline_get("slot_suffix");
    if (!b->slot) b->slot = xstrdup("");

    dtbo_t *d = dtbo_parse(b->img.data, b->img.len);
    if (!d) {
        err("DTBO 解析失败");
        base_close(b);
        return EX_ERR;
    }
    b->marked = prof_has_marker(d);
    b->dirty  = b->marked || prof_looks_modified(b->rs, d, dev);
    dtbo_free(d);
    return EX_OK;
}

void base_close(base_t *b)
{
    rules_free(b->rs);
    free(b->fp); free(b->slot); free(b->part);
    buf_free(&b->img);
    memset(b, 0, sizeof(*b));
}

/* ------------------------------------------------------ 同源判定 ------ */

/* cand 是不是当前分区改动之前的原厂内容。
 * 做法：记下 cand 里所有会被规则触及的原值，写回到当前分区内容上，结果应与 cand 完全一致。
 * 返回仍不一致的条目数；-1 表示条目都对不上（别的机型或损坏）；-2 表示 cand 自己就被改过。 */
static int same_base(base_t *b, const uint8_t *img, size_t len)
{
    dtbo_t *c = dtbo_parse(img, len);
    if (!c) return -1;
    if (prof_has_marker(c) || prof_looks_modified(b->rs, c, b->dev)) { dtbo_free(c); return -2; }
    dtbo_t *l = dtbo_parse(b->img.data, b->img.len);
    snapshot *s = prof_snapshot(b->rs, c, b->fp, b->dev, "stock", len);
    int r = -1;
    if (l && prof_restore_baseline(s, l) >= 0) r = prof_diff(l, c);
    snap_free(s);
    if (l) dtbo_free(l);
    dtbo_free(c);
    return r;
}

char *base_find_backup(base_t *b, buf_t *out)
{
    char *dir = bak_dir();
    char *best = NULL;
    buf_t bimg; buf_init(&bimg);
    if (out) buf_init(out);
    DIR *dp = opendir(dir);
    struct dirent *de;
    while (dp && (de = readdir(dp)) != NULL) {
        if (de->d_name[0] == '.' || !ends_with(de->d_name, ".img")) continue;
        char *p = path_join(dir, de->d_name);
        buf_t img; buf_init(&img);
        int ok = file_size(p) == (long)b->img.len && file_read(p, &img) == 0;
        if (ok) {   /* 有 .md5 就先核对，损坏的备份不能用 */
            size_t ln = strlen(p) + 5;
            char *mp = xmalloc(ln);
            snprintf(mp, ln, "%s.md5", p);
            char *want = read_line_file(mp), hex[33];
            md5_str(img.data, img.len, hex);
            if (want && *want && strncmp(want, hex, 32) != 0) ok = 0;
            free(want); free(mp);
        }
        if (ok) {
            ok = b->dirty ? same_base(b, img.data, img.len) == 0
                          : memcmp(img.data, b->img.data, img.len) == 0;
        }
        /* 原样导出的优先于重建的 */
        if (ok && (!best || (strstr(best, "_rebuilt") && !strstr(p, "_rebuilt")))) {
            free(best); buf_free(&bimg);
            best = p; bimg = img;
        } else { free(p); buf_free(&img); }
    }
    if (dp) closedir(dp);
    free(dir);
    if (best && out) *out = bimg; else buf_free(&bimg);
    return best;
}

/* -------------------------------------------------------------- 快照 -- */

static int snap_store(base_t *b, dtbo_t *d, const char *source, uint64_t partsize)
{
    snapshot *s = prof_snapshot(b->rs, d, b->fp, b->dev, source, partsize);
    char *dir = obk_path("stock");
    mkdir_p(dir);
    free(dir);
    char *sp = obk_snap_path(b->fp);
    int rc = snap_save(s, sp), n = 0;
    for (snap_item *it = s->items; it; it = it->next) n++;
    static const char *zh[][2] = { { "live", "当前分区" }, { "stock", "官方镜像" },
                                   { "backup", "救砖备份" }, { "dirty", "已改动过的分区" } };
    const char *t = source;
    for (size_t i = 0; i < sizeof(zh) / sizeof(zh[0]); i++) if (str_eq(source, zh[i][0])) t = zh[i][1];
    if (rc == 0) info("已记录 %d 项原厂值，来源: %s", n, t);
    else err("写入快照失败 %s", sp);
    free(sp);
    snap_free(s);
    return rc == 0 ? EX_OK : EX_ERR;
}

int base_snapshot(base_t *b, const char *stock, int allow_dirty)
{
    if (stock) {
        buf_t img;
        if (file_read(stock, &img) != 0) { err("读取 %s 失败", stock); return EX_ERR; }
        int k = same_base(b, img.data, img.len);
        int rc = EX_ERR;
        if (k == -2)      err("%s 本身就是改过的，不能当作原厂镜像", base_name(stock));
        else if (k < 0)   err("%s 的条目与当前分区对不上，不是本机型的 dtbo", base_name(stock));
        else {
            if (k > 0) warn("%s 与当前分区有 %d 个条目存在本模块之外的差异，"
                            "请确认它对应的是当前系统版本", base_name(stock), k);
            dtbo_t *d = dtbo_parse(img.data, img.len);
            rc = snap_store(b, d, "stock", img.len);
            dtbo_free(d);
        }
        buf_free(&img);
        return rc;
    }

    if (!b->dirty) {
        dtbo_t *d = dtbo_parse(b->img.data, b->img.len);
        int rc = snap_store(b, d, "live", b->img.len);
        dtbo_free(d);
        return rc;
    }

    /* 分区已被改过：先找安装时导出的原厂镜像 */
    buf_t bimg;
    char *bp = base_find_backup(b, &bimg);
    if (bp) {
        info("分区已被改动过，改用备份 %s 作为原厂基线", base_name(bp));
        dtbo_t *d = dtbo_parse(bimg.data, bimg.len);
        int rc = snap_store(b, d, "backup", bimg.len);
        dtbo_free(d); buf_free(&bimg); free(bp);
        return rc;
    }

    /* 再看已有快照：写回之后不再像改过的，才算可信 */
    char *sp = obk_snap_path(b->fp);
    snapshot *old = snap_load(sp);
    free(sp);
    dtbo_t *d = dtbo_parse(b->img.data, b->img.len);
    int restored = old ? prof_restore_baseline(old, d) : -1;
    prof_strip_marker(d);
    int trusted = restored >= 0 && !str_eq(old->source, "dirty") &&
                  !prof_looks_modified(b->rs, d, b->dev);
    int rc;
    if (trusted) {
        info("分区已被改动过，沿用已有的原厂快照");
        rc = snap_store(b, d, old->source, b->img.len);
    } else if (allow_dirty) {
        warn("没有可信的原厂基线，以当前内容为准，还原后不等于出厂状态");
        rc = snap_store(b, d, "dirty", b->img.len);
    } else {
        err("分区已被改动过，且没有找到可信的原厂快照或备份");
        rc = EX_DIRTY_BASE;
    }
    snap_free(old);
    dtbo_free(d);
    return rc;
}

/* 快照写回之后仍像改过的，说明当初记录的就不是原厂值 */
static int snap_usable(base_t *b, snapshot *s)
{
    dtbo_t *d = dtbo_parse(b->img.data, b->img.len);
    int ok = prof_restore_baseline(s, d) >= 0;
    if (ok && !str_eq(s->source, "dirty")) ok = !prof_looks_modified(b->rs, d, b->dev);
    dtbo_free(d);
    return ok;
}

int base_need_snapshot(base_t *b, snapshot **out)
{
    char *sp = obk_snap_path(b->fp);
    snapshot *s = snap_load(sp);
    if (s && !snap_usable(b, s)) {
        warn("已有的原厂快照不可信，正在重新建立");
        if (base_snapshot(b, NULL, 0) == EX_OK) { snap_free(s); s = snap_load(sp); }
        else {
            /* 修不了就如实降级：功能照常应用，但不再声称能还原到出厂 */
            free(s->source);
            s->source = xstrdup("dirty");
        }
    } else if (!s) {
        /* 系统更新会换掉指纹并把官方 dtbo 写回分区，此时直接重新记录即可 */
        info("当前系统版本还没有原厂快照，正在建立");
        int rc = base_snapshot(b, NULL, 0);
        if (rc != EX_OK) {
            free(sp);
            return rc == EX_DIRTY_BASE ? EX_NO_SNAP : rc;
        }
        s = snap_load(sp);
    }
    free(sp);
    if (!s) { err("读取原厂快照失败"); return EX_NO_SNAP; }
    *out = s;
    return EX_OK;
}

/* ---------------------------------------------------------- 救砖备份 -- */

/* 版本号里只保留文件名安全的字符，连续的其他字符合并成一个下划线 */
static char *version_tag(const char *dev)
{
    char *id = getprop("ro.build.display.id");
    if (!id) id = getprop("ro.build.version.incremental");
    buf_t t; buf_init(&t);
    const char *p = id ? id : "sys";
    size_t dl = strlen(dev);   /* 版本号多以机型开头，文件名里已经有了 */
    if (strncmp(p, dev, dl) == 0 && p[dl] == '_') p += dl + 1;
    for (; *p && t.len < 40; p++) {
        int keep = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') ||
                   (*p >= 'A' && *p <= 'Z') || *p == '.' || *p == '-';
        if (keep) buf_u8(&t, (uint8_t)*p);
        else if (t.len && t.data[t.len - 1] != '_') buf_u8(&t, '_');
    }
    while (t.len && t.data[t.len - 1] == '_') t.len--;
    if (!t.len) buf_append(&t, "sys", 3);
    buf_u8(&t, 0);
    free(id);
    return (char *)t.data;
}

static char *write_backup(base_t *b, const char *dir, const buf_t *img, const char *sfx)
{
    char *tag = version_tag(b->dev), fh[33], hex[33];
    /* 指纹摘要保证每个系统版本各有一份，版本号只是给人看的 */
    md5_str(b->fp, strlen(b->fp), fh);
    fh[8] = 0;
    buf_t nm; buf_init(&nm);
    buf_printf(&nm, "dtbo_%s_%s_%s%s.img", b->dev, tag, fh, sfx);
    buf_u8(&nm, 0);
    free(tag);
    char *p = path_join(dir, (char *)nm.data);
    buf_free(&nm);
    if (file_replace(p, img->data, img->len) != 0) {
        err("写入备份 %s 失败，请检查内置存储剩余空间", p);
        free(p);
        return NULL;
    }
    md5_str(img->data, img->len, hex);
    size_t ln = strlen(p) + 5;
    char *mp = xmalloc(ln);
    snprintf(mp, ln, "%s.md5", p);
    file_write(mp, hex, 32);
    free(mp);
    return p;
}

static void write_guide(base_t *b, const char *dir, const char *path, const char *hex, int rebuilt)
{
    const char *f = base_name(path);
    buf_t t; buf_init(&t);
    buf_printf(&t,
        "本机 dtbo 原厂备份\n==================\n\n"
        "机型        : %s\n系统指纹    : %s\n分区        : %s\n备份文件    : %s\nMD5         : %s\n\n",
        b->dev, b->fp, b->part, f, hex);
    if (rebuilt) buf_printf(&t,
        "说明: 当前分区在备份之前已被改过，这一份由原厂快照重建，\n"
        "      设备树内容与原厂一致，但不是官方文件的逐字节副本。\n\n");
    buf_printf(&t,
        "如果改动后无法开机：\n\n"
        "1. 进入 fastboot（关机后音量下 + 电源，或 adb reboot bootloader）\n"
        "2. 在电脑上确认能识别设备：\n       fastboot devices\n"
        "3. 回刷本备份：\n       fastboot flash dtbo%s %s\n"
        "4. 重启：\n       fastboot reboot\n\n"
        "若装有第三方 recovery，也可以直接刷入 obk-restore.zip，\n"
        "它会使用与最近一次写入对应的那份备份。\n\n"
        "每个系统版本各有一份备份，系统更新后请重新拷一次。\n"
        "务必先把本目录整个拷到电脑。手机进不了系统时，这里的文件就取不到了。\n",
        b->slot, f);
    char *gp = path_join(dir, "救砖说明.txt");
    file_write(gp, t.data, t.len);
    free(gp);
    buf_free(&t);
}

/* 由快照重建原厂内容，外层 AVB 沿用当前分区自带的 vbmeta */
static int rebuild_stock(base_t *b, snapshot *s, buf_t *out)
{
    dtbo_t *d = dtbo_parse(b->img.data, b->img.len);
    if (!d) return -1;
    buf_t pk;
    int rc = -1;
    if (prof_restore_baseline(s, d) >= 0) {
        prof_strip_marker(d);
        if (dtbo_pack(d, &pk) == 0) {
            avb_layout lay;
            buf_t vb;
            if (avb_probe(b->img.data, b->img.len, &lay) == 0 && lay.form == AVB_FORM_FOOTER &&
                avb_extract_vbmeta(b->img.data, b->img.len, &lay, &vb) == 0) {
                rc = avb_graft(pk.data, pk.len, vb.data, vb.len, lay.orig_image_size, b->img.len, out);
                buf_free(&vb);
            } else if (pk.len <= b->img.len) {
                buf_init(out);
                buf_append(out, pk.data, pk.len);
                buf_zero(out, b->img.len - pk.len);
                rc = 0;
            }
            if (rc == 0 && image_recheck(out, d) != 0) { buf_free(out); rc = -1; }
            buf_free(&pk);
        }
    }
    dtbo_free(d);
    return rc;
}

int base_backup(base_t *b, char **path_out)
{
    char *dir = bak_dir();
    if (mkdir_p(dir) != 0) { err("无法创建备份目录 %s", dir); free(dir); return EX_ERR; }

    buf_t img; buf_init(&img);
    char *p = base_find_backup(b, &img);
    if (!p && !b->dirty) {
        p = write_backup(b, dir, &b->img, "");
        if (p) { buf_append(&img, b->img.data, b->img.len); info("已导出原厂 dtbo 备份"); }
    } else if (!p) {
        char *sp = obk_snap_path(b->fp);
        snapshot *s = snap_load(sp);
        free(sp);
        if (s && !str_eq(s->source, "dirty") && rebuild_stock(b, s, &img) == 0) {
            p = write_backup(b, dir, &img, "_rebuilt");
            if (p) info("已由原厂快照重建一份备份");
        }
        snap_free(s);
    }
    if (!p) {
        warn("没有得到当前系统版本的原厂备份");
        free(dir); buf_free(&img);
        return EX_ERR;
    }

    char hex[33];
    md5_str(img.data, img.len, hex);
    write_guide(b, dir, p, hex, strstr(base_name(p), "_rebuilt") != NULL);

    /* 救砖包据此直接定位文件，不必再靠指纹去猜 */
    buf_t c; buf_init(&c);
    buf_printf(&c, "file=%s\nmd5=%s\nslot=%s\nfingerprint=%s\n", base_name(p), hex, b->slot, b->fp);
    char *cp = obk_path("restore.conf");
    file_replace(cp, c.data, c.len);
    free(cp);
    buf_free(&c); buf_free(&img); free(dir);
    if (path_out) *path_out = p; else free(p);
    return EX_OK;
}

/* --------------------------------------------------------------- AVB -- */

int base_cache_avb(const buf_t *src, const char *from, const char *fp)
{
    avb_layout lay;
    if (avb_probe(src->data, src->len, &lay) != 0 || lay.form == AVB_FORM_NONE) {
        err("%s 中没有可用的 AVB 信息", from);
        return EX_ERR;
    }
    buf_t vb;
    if (avb_extract_vbmeta(src->data, src->len, &lay, &vb) != 0) {
        err("抽取 vbmeta 失败");
        return EX_ERR;
    }
    avb_params p;
    if (avb_parse_vbmeta(vb.data, vb.len, &p) != 0) {
        err("解析 vbmeta 失败");
        buf_free(&vb);
        return EX_ERR;
    }
    char *dir = obk_avb_dir();
    mkdir_p(dir);
    int rc = avb_params_save(&p, dir);
    char *bp = path_join(dir, "vbmeta.blob");
    if (file_write(bp, vb.data, vb.len) != 0) rc = -1;
    free(bp);
    char fh[33];
    md5_str(fp ? fp : "", fp ? strlen(fp) : 0, fh);
    buf_t m; buf_init(&m);
    buf_printf(&m, "form=%s\norig_image_size=%llu\npartition_size=%llu\nvbmeta_size=%llu\nfingerprint=%s\n",
               avb_form_name(lay.form), (unsigned long long)lay.orig_image_size,
               (unsigned long long)src->len, (unsigned long long)lay.vbmeta_size, fh);
    char *lp = path_join(dir, "layout.conf");
    if (file_write(lp, m.data, m.len) != 0) rc = -1;
    free(lp);
    buf_free(&m);
    if (rc == 0) info("已固化 AVB 参数 (vbmeta %zu 字节)", vb.len);
    else err("写入 AVB 参数失败 %s", dir);
    free(dir);
    avb_params_free(&p);
    buf_free(&vb);
    return rc == 0 ? EX_OK : EX_ERR;
}

int base_ensure_avb(base_t *b)
{
    char *dir = obk_avb_dir(), *lp = path_join(dir, "layout.conf"), *bp = path_join(dir, "vbmeta.blob");
    char *have = conf_get(lp, "fingerprint"), want[33];
    md5_str(b->fp, strlen(b->fp), want);
    int fresh = have && str_eq(have, want) && file_exists(bp);
    free(have); free(lp); free(bp); free(dir);
    if (fresh) return EX_OK;
    /* 能正常开机的分区，它自带的 vbmeta 就是能用的那一份。
       系统更新后这里得到的是新版本的官方内容，不会再把旧版本的拼上去。 */
    return base_cache_avb(&b->img, b->part, b->fp);
}

/* ---------------------------------------------------------- 镜像组装 -- */

static int compose_selfsign(const buf_t *packed, size_t partsize, buf_t *out)
{
    char *dir = obk_avb_dir();
    avb_params p;
    int rc = avb_params_load(&p, dir);
    free(dir);
    if (rc != 0) { err("缺少 AVB 参数缓存，请先执行 obk avb cache"); return EX_ERR; }

    /* 按原算法位数挑密钥，找不到再退回默认 */
    int bits = p.algorithm == AVB_ALG_SHA256_RSA2048 ? 2048 :
               p.algorithm == AVB_ALG_SHA256_RSA8192 ? 8192 : 4096;
    char *pd = obk_prof_dir(), nm[64];
    snprintf(nm, sizeof(nm), "avb_key_%d.bin", bits);
    char *kp = path_join(pd, nm);
    if (!file_exists(kp)) { free(kp); kp = path_join(pd, "avb_key.bin"); }
    free(pd);
    buf_t kb; buf_init(&kb);
    rsa_key key;
    rc = EX_ERR;
    if (file_read(kp, &kb) != 0 || rsa_key_load(kb.data, kb.len, &key) != 0)
        err("缺少可用的签名密钥 %s", kp);
    else if (avb_sign(packed->data, packed->len, &p, &key, partsize, out) == 0) rc = EX_OK;
    buf_free(&kb);
    free(kp);
    avb_params_free(&p);
    return rc;
}

static int compose_graft(const buf_t *packed, size_t partsize, buf_t *out)
{
    char *dir = obk_avb_dir(), *bp = path_join(dir, "vbmeta.blob"), *lp = path_join(dir, "layout.conf");
    buf_t vb;
    int rc = EX_ERR;
    if (file_read(bp, &vb) != 0) {
        err("缺少官方 vbmeta 缓存，请先执行 obk avb cache");
        rc = EX_NEED_STOCK;
    } else {
        char *o = conf_get(lp, "orig_image_size");
        uint64_t orig = o ? strtoull(o, NULL, 10) : 0;
        free(o);
        if (avb_graft(packed->data, packed->len, vb.data, vb.len, orig, partsize, out) == 0) rc = EX_OK;
        buf_free(&vb);
    }
    free(dir); free(bp); free(lp);
    return rc;
}

int image_compose(avb_mode mode, const buf_t *packed, size_t partsize, buf_t *out)
{
    buf_init(out);
    int rc;
    if (mode == MODE_SELFSIGN)      rc = compose_selfsign(packed, partsize, out);
    else if (mode == MODE_GRAFT)    rc = compose_graft(packed, partsize, out);
    else if (mode == MODE_RAW) {
        if (packed->len > partsize) { err("打包结果超出分区"); return EX_ERR; }
        buf_append(out, packed->data, packed->len);
        buf_zero(out, partsize - packed->len);
        rc = EX_OK;
    } else { err("当前状态不允许写入"); return EX_CHECK_HARD; }
    if (rc == EX_OK && out->len != partsize) {
        err("最终镜像 %zu 与分区 %zu 不符，拒绝写入", out->len, partsize);
        buf_free(out);
        rc = EX_ERR;
    }
    return rc;
}

int image_recheck(const buf_t *image, dtbo_t *expect)
{
    dtbo_t *r = dtbo_parse(image->data, image->len);
    if (!r) return -1;
    int k = prof_diff(expect, r);
    dtbo_free(r);
    return k == 0 ? 0 : -1;
}

int image_commit(base_t *b, const buf_t *image)
{
    info("正在写入 %s", b->part);
    int ok = part_write(b->part, image->data, image->len) == 0;
    if (!ok) err("写入失败");
    buf_t back; buf_init(&back);
    if (ok && (part_read(b->part, &back) != 0 || back.len < image->len ||
               memcmp(back.data, image->data, image->len) != 0)) {
        err("写入后回读不一致");
        ok = 0;
    }
    buf_free(&back);
    if (!ok) {
        err("正在用原内容恢复");
        if (part_write(b->part, b->img.data, b->img.len) != 0) err("恢复失败，请勿重启，立即用备份回刷");
        return EX_ERR;
    }
    char hex[33];
    md5_str(image->data, image->len, hex);
    char *mp = obk_path("dtbo.md5");
    file_write(mp, hex, 32);
    free(mp);
    info("写入完成并已回读校验");
    return EX_OK;
}
