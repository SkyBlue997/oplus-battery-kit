#!/system/bin/sh
# ============================================================================
#  oplus battery kit - 开机
#    1) 刷新深放计数，让新的策略表立即重算
#    2) 按配置恢复运行时开关
#    3) 检查 dtbo 分区里的内容与配置是否一致
#    4) 结果写回 module.prop，可在管理器里直接看到
#    5) 按需拉起恒压涓流守护
# ============================================================================

MODDIR=${0%/*}
OBK="$MODDIR/bin/obk"
PROF="$MODDIR/profiles"
DATA=/data/obk
LOG="$DATA/service.log"

# 安装流程没有走完（中途取消或失败）就什么都不做
[ -f "$MODDIR/installed" ] || exit 0

until [ "$(getprop sys.boot_completed)" = "1" ]; do sleep 5; done
sleep 8

mkdir -p "$DATA"
[ -f "$LOG" ] && [ "$(stat -c %s "$LOG" 2>/dev/null || echo 0)" -gt 262144 ] && : > "$LOG"
log() { echo "[$(date '+%F %T')] $*" >> "$LOG"; }
log "oplus battery kit  https://github.com/SkyBlue997/oplus-battery-kit  免费开源"

chmod 0755 "$OBK" 2>/dev/null
O="$OBK --profiles $PROF --root $DATA"
[ -x "$OBK" ] || { log "obk 不可执行"; exit 1; }

get()   { $O cfg get "$1" 2>/dev/null; }
on()    { [ "$(get "$1")" = "1" ]; }
# 默认开启的开关：没有设置过也算开
defon() { v="$(get "$1")"; [ -z "$v" ] || [ "$v" = "1" ]; }

# --- 1. 深放计数刷新与协议认证 ---------------------------------------------
# 还原为原厂之后，这两项默认动作也一并停掉
if on reverted; then
    log "当前为原厂状态"
else
    if $O batt refresh >/dev/null 2>&1; then log "深放计数已刷新"
    else log "深放计数节点不可用"; fi

    # UFCS 协议认证数据，载荷缺失或开关关闭时跳过
    if defon auth_ufcs && [ -f "$PROF/auth_ufcs.bin" ]; then
        $O batt auth ufcs >/dev/null 2>&1 && log "ufcs 认证已下发" || log "ufcs 认证下发失败"
    fi
fi

# --- 2. 运行时开关 ---------------------------------------------------------
# 协议开机即为允许状态，只需要处理被关掉的
for p in pps ufcs svooc; do
    defon "proto_$p" && continue
    if $O batt proto "$p" off >/dev/null 2>&1; then log "协议 $p 已关闭"
    else log "协议 $p 关闭失败"; fi
done

if defon lock_votes; then
    $O batt lockvotes on >/dev/null 2>&1 && log "系统充电限流已解除并锁定"
fi

if on fake_temp; then
    $O batt faketemp on >/dev/null 2>&1 && log "温度伪装已开启"
fi

# --- 3. dtbo 内容 ----------------------------------------------------------
LIST="$($O --json prof list 2>/dev/null)"
PEND="$(echo "$LIST" | grep -o '"pending":true' | wc -l | tr -d ' ')"
ACTIVE="$(echo "$LIST" | grep -o '"active":true' | wc -l | tr -d ' ')"
STATUS=""
if [ "${PEND:-0}" -gt 0 ]; then
    case "$LIST" in
        *'"stock":true'*)
            if [ -f "$DATA/dtbo.md5" ]; then
                STATUS="系统更新后 dtbo 已变回官方内容，请在 WebUI 点应用 | "
            else
                STATUS="功能尚未写入 dtbo，请在 WebUI 点应用 | "
            fi ;;
        *)  STATUS="有 ${PEND} 项改动未写入，请在 WebUI 点应用 | " ;;
    esac
fi

# --- 4. 生效判定 -----------------------------------------------------------
BATT="$($O --json batt status 2>/dev/null)"
num() { echo "$BATT" | sed -n "s/.*\"$1\": *\(-\{0,1\}[0-9]*\).*/\1/p" | head -n 1; }
UV="$(num vbat_uv)"; FCC="$(num fcc)"; CC="$(num cycle_count)"

if [ -n "$UV" ] && [ "$UV" -gt 0 ] 2>/dev/null; then
    if on reverted; then
        STATUS="已还原为原厂"
    elif echo "$LIST" | tr '{' '\n' | grep '"id":"ddrc"' | grep -q '"active":true'; then
        if [ "$UV" -le 2800 ]; then STATUS="${STATUS}降容策略已解除"
        else STATUS="${STATUS}未生效(截止 ${UV}mV)，断开充电器后重启"; fi
    else
        STATUS="${STATUS}官方参数"
    fi
    STATUS="$STATUS  截止=${UV}mV FCC=${FCC:-?}mAh 循环=${CC:-?} 生效段=${ACTIVE:-0}"
else
    STATUS="${STATUS}读不到电池节点，可能非该充电框架机型"
fi
log "$STATUS"

# --- 5. module.prop --------------------------------------------------------
# 管理器列表里那行描述是最常被看到的位置，顺带带上项目地址
[ -f "$MODDIR/module.prop.bak" ] && cp -f "$MODDIR/module.prop.bak" "$MODDIR/module.prop"
sed -i "s#^description=.*#description=${STATUS}  |  免费开源 github.com/SkyBlue997/oplus-battery-kit#" \
    "$MODDIR/module.prop"

# --- 6. 恒压守护 -----------------------------------------------------------
if on cv_daemon; then
    if $O daemon start >/dev/null 2>&1; then log "恒压涓流守护已启动"
    else log "恒压涓流守护启动失败"; fi
fi
