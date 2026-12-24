# 安装期界面与按键读取
#
# 在管理器里安装时 ui_print 就是 echo。带界面输出的函数一旦放进 $( ) 里，
# 菜单文字会连同结果一起被变量吞掉，用户看不到菜单，选择也对不上。
# 因此这里的函数一律不靠标准输出返回结果：按键放在 KEY，菜单选择放在 CHOICE。

BAR="-------------------------------------------------"

ui_br()  { ui_print "$BAR"; }
ui_nl()  { ui_print " "; }
ui_kv()  { ui_print "$(printf '  %-12s %s' "$1" "$2")"; }

# 等一次按键，结果放在 KEY: up / down / power
read_key() {
    local ev type code state miss=0
    KEY=""
    while :; do
        ev="$(getevent -qlc 1 2>/dev/null)"
        if [ -z "$ev" ]; then
            miss=$((miss + 1))
            [ "$miss" -ge 200 ] && abort_clean "读不到按键事件"
            continue
        fi
        miss=0
        type="$(echo "$ev" | awk '{print $2}')"
        [ "$type" = "EV_KEY" ] || continue
        state="$(echo "$ev" | awk '{print $4}')"
        [ "$state" = "DOWN" ] || continue
        code="$(echo "$ev" | awk '{print $3}')"
        case "$code" in
            KEY_VOLUMEUP)   KEY=up;    return 0 ;;
            KEY_VOLUMEDOWN) KEY=down;  return 0 ;;
            KEY_POWER)      KEY=power; return 0 ;;
        esac
    done
}

# 每个提问结束后画一条分隔线，开头不画，避免与前一段的分隔线重复

# ask2 "问题" "音量+ 含义" "音量- 含义" -> 0 表示选了音量+
ask2() {
    ui_nl
    ui_print "  $1"
    ui_print "    音量+   $2"
    ui_print "    音量-   $3"
    ui_nl
    read_key
    if [ "$KEY" = "up" ]; then
        ui_print "  已选择: $2"; ui_br; return 0
    fi
    ui_print "  已选择: $3"; ui_br; return 1
}

# ask3 "问题" "+含义" "-含义" "电源含义" -> 结果放在 CHOICE: up / down / power
ask3() {
    ui_nl
    ui_print "  $1"
    ui_print "    音量+   $2"
    ui_print "    音量-   $3"
    ui_print "    电源键  $4"
    ui_nl
    read_key
    CHOICE="$KEY"
    case "$CHOICE" in
        up)    ui_print "  已选择: $2" ;;
        down)  ui_print "  已选择: $3" ;;
        power) ui_print "  已选择: $4" ;;
    esac
    ui_br
}

# 仅提示，等待确认
ack() {
    ui_br
    ui_nl
    ui_print "  $1"
    ui_nl
    ui_print "    音量+   继续"
    ui_print "    音量-   退出安装"
    ui_nl
    read_key
    [ "$KEY" = "up" ] || abort_clean "已取消"
    ui_br
}

# 中止安装。必须走管理器的 abort：它会删掉已解包的模块目录，
# 只 exit 的话残留目录会在重启后被当成正常模块激活。
abort_clean() {
    ui_nl
    ui_print "  $1"
    ui_print "  安装中止，dtbo 分区未被写入，模块不会生效"
    ui_nl
    if type abort >/dev/null 2>&1; then abort " "; fi
    [ -n "$MODPATH" ] && rm -rf "$MODPATH"
    exit 1
}
