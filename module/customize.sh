#!/system/bin/sh
# ============================================================================
#  oplus battery kit - 安装流程
#
#  识别机型 -> 记录原厂值 -> 导出救砖备份 -> 选择功能 -> 应用
#  之后所有功能都可在 WebUI 里勾选并一键应用，无需再刷本包。
# ============================================================================

[ -f "$MODPATH/lib/ui.sh" ] || abort "! 缺少 lib/ui.sh"
. "$MODPATH/lib/ui.sh"

OBK="$MODPATH/bin/obk"
PROF="$MODPATH/profiles"
DATA=/data/obk
STOCK_IMG=/sdcard/dtbo_stock.img

chmod 0755 "$OBK" 2>/dev/null
[ -x "$OBK" ] || abort "! bin/obk 不可执行"

O="$OBK --profiles $PROF --root $DATA"
mkdir -p "$DATA"

# 执行 obk 并把输出逐行显示出来，返回它的退出码
show() {
    "$@" > "$DATA/last.out" 2>&1
    SHOW_RC=$?
    while IFS= read -r l; do ui_print "  $l"; done < "$DATA/last.out"
    return $SHOW_RC
}
# 从 JSON 里取某个功能段的布尔字段
sec_flag() { $O --json prof list 2>/dev/null | tr '{' '\n' | sed -n "s/.*\"id\":\"$1\".*\"$2\":\([a-z]*\).*/\1/p"; }
json_flag() { echo "$1" | sed -n "s/.*\"$2\": *\"\{0,1\}\([a-z]*\).*/\1/p" | head -n 1; }

# ------------------------------------------------------------- 机型 -----
MODEL="$(getprop ro.product.vendor.name)"
[ -n "$MODEL" ] || MODEL="$(getprop ro.product.name)"
SLOT="$(getprop ro.boot.slot_suffix)"
PART="/dev/block/bootdevice/by-name/dtbo${SLOT}"
RULE="$(sed -n "s/^${MODEL}=//p" "$PROF/devices.map" 2>/dev/null | head -n 1)"

ui_nl
ui_print "  oplus battery kit"
ui_print "  https://github.com/SkyBlue997/oplus-battery-kit"
ui_nl
ui_print "  本模块完全免费、开源。"
ui_print "  若你是付费获得的，说明被转卖了，请去上面的地址自行获取。"
ui_nl
ui_kv "机型"     "${MODEL:-未知}"
ui_kv "规则"     "${RULE:-无}"
ui_kv "系统"     "$(getprop ro.build.version.release)  $(getprop ro.build.display.id)"
ui_kv "分区"     "$PART"
ui_br

[ -n "$RULE" ] || abort_clean "不支持的机型 ${MODEL:-未知}"
[ -e "$PART" ] || abort_clean "找不到 dtbo 分区"
[ -f "$PROF/$RULE.rule" ] || abort_clean "缺少规则文件 $RULE.rule"

# --------------------------------------------------------- 状态探测 -----
show $O avb detect
DET_RC=$?
ui_br
[ "$DET_RC" -eq 11 ] && abort_clean "AVB 状态不满足安装条件，详见上方说明"

DET="$($O --json avb detect 2>/dev/null)"
DIRTY="$(json_flag "$DET" snapshot_dirty)"
if [ "$(json_flag "$DET" bl_locked)" = "true" ]; then
    ack "引导参数显示已锁定。隐藏 root 的工具会伪造这一项；若确实没有解锁，写坏后将无法用 fastboot 恢复。确认已解锁再继续。"
fi

ui_print "  正在校验 DTBO 容器..."
show $O dtbo selftest || abort_clean "DTBO 容器空转往返未通过，拒绝继续"
ui_br

# --------------------------------------------------------- 告知 ---------
ui_nl
ui_print "  只要改动 dtbo，就会一并执行:"
ui_print "    移除 LCF 充电结束策略"
ui_print "      快充末段不再由内核按低电流判满，充满后可能仍有小电流。"
ui_print "      建议在 WebUI 里启用恒压涓流守护接管末段。"
ui_nl
ui_br
ui_print "  免责声明"
ui_nl
ui_print "  本模块修改电池管理与充电控制行为，与设备制造商无任何关联，"
ui_print "  未获得其认可或授权。按现状提供，不附带任何担保。"
ui_nl
ui_print "  可能导致:"
ui_print "    电池加速衰减、鼓包、损坏乃至起火"
ui_print "    充电控制异常、过充或过热"
ui_print "    设备无法开机、数据丢失、硬件永久损坏"
ui_print "    制造商保修失效"
ui_nl
ui_print "  在法律允许的最大范围内，作者不对由此产生的任何直接或间接"
ui_print "  损害承担责任。是否使用由你自行决定并承担全部后果。"
ui_nl
ui_print "  完整条款见项目仓库 README 的免责声明一节。"
ack "已阅读并接受上述条款，继续安装？"

# --------------------------------------------------------- 原厂基线 -----
ui_print "  正在记录原厂值..."
BASE_RC=1
if [ "$DIRTY" = "true" ] && [ -f "$STOCK_IMG" ]; then
    ui_print "  使用 $STOCK_IMG 作为原厂基线"
    show $O snap create --stock "$STOCK_IMG"
    BASE_RC=$?
fi
if [ "$BASE_RC" -ne 0 ]; then
    show $O snap create
    BASE_RC=$?
fi
if [ "$BASE_RC" -eq 22 ]; then
    ui_nl
    ui_print "  当前 dtbo 已被改动过，也没有找到可信的原厂备份。"
    ui_print "  可以退出后把官方包里对应版本的 dtbo 改名为 dtbo_stock.img，"
    ui_print "  放到内置存储根目录再重刷。"
    ack "也可以直接继续：以当前内容为基线，以后「还原」只能回到现在的状态，不等于出厂。"
    show $O snap create --allow-dirty
    BASE_RC=$?
fi
[ "$BASE_RC" -eq 0 ] || abort_clean "记录原厂值失败"
ui_br

# ------------------------------------------------- 救砖备份（强制）-----
ui_print "  正在准备救砖备份..."
BK="$($O --quiet backup 2>/dev/null)"
if [ -n "$BK" ] && [ -f "$BK" ]; then
    ui_kv "备份"  "$BK"
    ui_kv "MD5"   "$(cat "$BK.md5" 2>/dev/null || md5sum "$BK" | awk '{print $1}')"
    ui_nl
    ui_print "  这份备份在手机内部，真变砖时取不出来。"
    ack "请先把 ${BK%/*} 整个拷到电脑，然后继续。"
elif $O snap info 2>/dev/null | grep -q dirty; then
    ack "没有原厂内容可以备份。请自行准备好官方 dtbo 再继续。"
else
    abort_clean "导出救砖备份失败，请确认内置存储剩余空间充足"
fi

# ------------------------------------------------- 从旧版本升级 -----
show $O cfg migrate

# 旧版本会在用户不知情时把调度模式改成 GKI。改错可能无法开机，只能由用户判断内核类型
if [ "$DIRTY" = "true" ] && [ -z "$($O cfg get hm_gki)" ] && [ "$(sec_flag hm_gki active)" = "true" ]; then
    ui_nl
    ui_print "  当前 dtbo 的内核调度模式是 GKI，只适合第三方内核。"
    ui_print "  旧版本会自动改成这样。官方内核应当改回官方模式。"
    if ask2 "你现在用的是哪种内核？" "官方内核，改回官方模式" "第三方内核，保持 GKI 模式"; then
        $O cfg set hm_gki=0 >/dev/null
    else
        $O cfg set hm_gki=1 >/dev/null
    fi
fi

# --------------------------------------------------------- 选择 ---------
ask3 "选择安装方式" \
    "推荐配置（两次按键完成）" \
    "逐项选择（按功能逐个确认）" \
    "仅安装，不改动 dtbo"

apply_needed=0
case "$CHOICE" in
up)
    $O cfg set ddrc=1 soc_smooth=1 chg_boost=1 batt_therm=0 \
               pdqc=0 soc_battery=0 dsi_timing=0 \
               proto_pps=1 proto_ufcs=1 proto_svooc=1 lock_votes=1 \
               fake_temp=0 cv_daemon=0 >/dev/null
    ui_nl
    ui_print "  推荐配置将启用:"
    ui_print "    解除深放降容"
    ui_print "    显示真实电量"
    ui_print "    UFCS 与 PPS 功率解锁"
    ui_print "    移除 LCF（必需）"
    ui_print "  不启用: 温度墙、温度伪装、恒压守护、调度模式"
    ui_nl
    if ask2 "是否同时抬高温度墙？" "抬高到 48/53 摄氏度" "保持原厂"; then
        $O cfg set batt_therm=1 fake_temp=1 >/dev/null
        ui_print "  已同时开启温度伪装（53 度档依赖它）"
    fi
    apply_needed=1
    ;;
down)
    # 取全部非强制、且本机有对应节点的 dtbo 段
    IDS="$($O --json prof list 2>/dev/null | tr '{' '\n' \
           | grep '"runtime":false' | grep '"supported":true' | grep -v '"force":true' \
           | sed -n 's/.*"id":"\([^"]*\)".*/\1/p')"
    TOTAL="$(echo "$IDS" | grep -c .)"
    [ "$TOTAL" -gt 0 ] || ui_print "  读不到功能列表，dtbo 保持原样。"
    IDX=0
    PICKED=0
    for id in $IDS; do
        IDX=$((IDX + 1))
        T="$($O prof show "$id" 2>/dev/null)"
        TITLE="$(echo "$T" | sed -n 's/^标题  *//p')"
        WARNTXT="$(echo "$T" | sed -n 's/^警告  *//p')"
        DEF="$(echo "$T" | sed -n 's/^当前开关  *//p')"
        ui_nl
        ui_print "  [$IDX/$TOTAL] $TITLE"
        [ -n "$WARNTXT" ] && ui_print "        $WARNTXT"
        if ask2 "是否启用？（当前设定 $DEF）" "启用" "不启用"; then
            $O cfg set "$id=1" >/dev/null
            PICKED=$((PICKED + 1))
        else
            $O cfg set "$id=0" >/dev/null
        fi
    done
    if [ "$TOTAL" -gt 0 ]; then
        apply_needed=1
        if [ "$PICKED" -eq 0 ]; then
            ui_nl
            ui_print "  没有启用可选功能，仍会移除 LCF（必需项）。"
            ui_print "  想完全不改动 dtbo，请重刷并选择「仅安装」。"
        fi
    fi
    ;;
*)
    ui_nl
    ui_print "  已安装 obk 与 WebUI，dtbo 未改动。"
    ui_print "  重启后在 WebUI 里勾选功能并一键应用。"
    ;;
esac

# --------------------------------------------------------- 应用 ---------
if [ "$apply_needed" -eq 1 ]; then
    ui_nl
    ui_print "  正在应用，请勿关机..."
    if ! show $O prof apply; then
        ui_nl
        ui_print "  应用未成功，dtbo 保持原样。"
        ui_print "  可在 WebUI 里关掉上面提示的功能后重试。"
        apply_needed=0
    fi
fi

# --------------------------------------------------------- 收尾 ---------
rm -f "$DATA/last.out" "$DATA/apply.out"
cp -f "$MODPATH/module.prop" "$MODPATH/module.prop.bak" 2>/dev/null
set_perm_recursive "$MODPATH" 0 0 0755 0644
set_perm "$OBK" 0 0 0755
: > "$MODPATH/installed"      # 开机脚本据此确认安装流程走完了

ui_br
ui_print "  安装完成"
ui_nl
if [ "$apply_needed" -eq 1 ]; then
    ui_print "  重启前请拔掉充电器，"
    ui_print "  深放计数刷新只在未充电时有意义。"
    ui_nl
    if [ "$(sec_flag ddrc active)" = "true" ]; then
        ui_print "  重启后自检:"
        ui_print "    cat /sys/class/oplus_chg/battery/vbat_uv"
        ui_print "  读数不高于 2800 表示降容策略已解除"
        ui_nl
    fi
fi
ui_print "  项目地址 https://github.com/SkyBlue997/oplus-battery-kit"
ui_print "  本模块免费开源，问题反馈与更新请以该地址为准。"
ui_br
ui_nl
