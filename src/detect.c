#include "detect.h"

const char *mode_name(avb_mode m)
{
    switch (m) {
    case MODE_GRAFT:    return "graft";
    case MODE_SELFSIGN: return "selfsign";
    case MODE_RAW:      return "raw";
    default:            return "blocked";
    }
}

static const char *tri_name(tri t)
{
    return t == TRI_YES ? "enabled" : t == TRI_NO ? "disabled" : "unknown";
}

/* avbctl 输出形如 "verification is enabled"，三态解析，失败不当作 enabled */
static tri read_avb_flag(const char *sub)
{
    char cmd[32];
    snprintf(cmd, sizeof(cmd), "get-%s", sub);
    const char *argv[] = { "avbctl", cmd, NULL };
    buf_t o;
    int rc = run_capture(argv, &o);
    if (rc != 0 || o.len == 0) { buf_free(&o); return TRI_UNKNOWN; }
    buf_u8(&o, 0);
    tri r = TRI_UNKNOWN;
    if (strstr((char *)o.data, "disabled"))     r = TRI_NO;
    else if (strstr((char *)o.data, "enabled")) r = TRI_YES;
    buf_free(&o);
    return r;
}

void detect_run(const uint8_t *img, size_t len, int dirty, detect_t *out)
{
    memset(out, 0, sizeof(*out));
    out->snapshot_dirty = dirty;

    out->verification = read_avb_flag("verification");
    out->verity       = read_avb_flag("verity");

    /* 伪装检测：prop 与 cmdline 不一致说明有模块在改 ro.boot.* */
    static const char *keys[] = { "veritymode", "verifiedbootstate",
                                  "flash.locked", "vbmeta.device_state", NULL };
    buf_t note; buf_init(&note);
    for (int i = 0; keys[i]; i++) {
        char pk[64];
        snprintf(pk, sizeof(pk), "ro.boot.%s", keys[i]);
        char *hard = cmdline_get(keys[i]);
        char *soft = getprop(pk);
        if (hard && soft && !str_eq(hard, soft)) {
            out->spoof_detected = 1;
            buf_printf(&note, "%s 被伪装(cmdline=%s prop=%s); ", keys[i], hard, soft);
        }
        free(hard); free(soft);
    }

    /* 引导状态仅作展示与保险丝 */
    char *locked = cmdline_get("flash.locked");
    char *vbs    = cmdline_get("verifiedbootstate");
    buf_t bl; buf_init(&bl);
    buf_printf(&bl, "%s/%s", locked ? locked : "?", vbs ? vbs : "?");
    buf_u8(&bl, 0);
    out->bl_state = (char *)bl.data;

    if (locked && str_eq(locked, "1")) out->bl_locked = 1;
    if (vbs && (str_eq(vbs, "green") || str_eq(vbs, "yellow"))) out->bl_locked = 1;
    free(locked); free(vbs);

    /* dtbo 形态 */
    avb_layout lay;
    if (img && len) {
        if (avb_probe(img, len, &lay) == 0) out->dtbo_form = lay.form;
        else out->dtbo_form = AVB_FORM_NONE;
    } else {
        out->dtbo_form = AVB_FORM_NONE;
    }

    /* 判定表 */
    if (out->bl_locked)
        buf_printf(&note, "引导参数显示已锁定。若是隐藏 root 的工具伪造的可以忽略；"
                          "若确实锁定，写坏 dtbo 后无法用 fastboot 回刷; ");
    if (out->verification == TRI_NO) {
        if (out->dtbo_form == AVB_FORM_FOOTER) {
            out->mode = MODE_SELFSIGN;
            out->mode_locked = 0;
        } else {
            out->mode = MODE_RAW;
            out->mode_locked = 1;
            buf_printf(&note, "dtbo 无 AVB footer，直接裸写; ");
        }
    } else {
        /* 校验开启或未知，一律保守走免解拼接 */
        if (out->dtbo_form == AVB_FORM_FOOTER) {
            /* 分区若是原厂内容，自带的 vbmeta 就是官方那一份，不需要另外提供镜像 */
            out->mode = MODE_GRAFT;
            out->mode_locked = 1;
        } else {
            out->mode = MODE_BLOCKED;
            out->mode_locked = 1;
            out->block_reason = xstrdup(
                "AVB 校验仍开启但 dtbo 没有可用的 AVB footer，"
                "既不能裸写也没有官方 vbmeta 可搬。请先关闭 AVB 校验后重试。");
        }
    }

    buf_u8(&note, 0);
    out->note = (char *)note.data;
}

void detect_free(detect_t *d)
{
    free(d->block_reason);
    free(d->note);
    free(d->bl_state);
    memset(d, 0, sizeof(*d));
}

void detect_json(const detect_t *d, buf_t *b)
{
    buf_printf(b, "{\n");
    buf_printf(b, "  \"verification\": \"%s\",\n", tri_name(d->verification));
    buf_printf(b, "  \"verity\": \"%s\",\n", tri_name(d->verity));
    buf_printf(b, "  \"dtbo_form\": \"%s\",\n", avb_form_name(d->dtbo_form));
    buf_printf(b, "  \"mode\": \"%s\",\n", mode_name(d->mode));
    buf_printf(b, "  \"mode_locked\": %s,\n", d->mode_locked ? "true" : "false");
    buf_printf(b, "  \"spoof_detected\": %s,\n", d->spoof_detected ? "true" : "false");
    buf_printf(b, "  \"bl_locked\": %s,\n", d->bl_locked ? "true" : "false");
    buf_printf(b, "  \"snapshot_dirty\": %s,\n", d->snapshot_dirty ? "true" : "false");
    buf_printf(b, "  \"bl_state\": ");
    json_escape(b, d->bl_state);
    buf_printf(b, ",\n  \"note\": ");
    json_escape(b, d->note);
    buf_printf(b, ",\n  \"block_reason\": ");
    json_escape(b, d->block_reason);
    buf_printf(b, "\n}\n");
}
