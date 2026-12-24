# 只有在 KernelSU 一类不执行 update-binary 的管理器里才会走到这里。
# 能进系统就不需要救砖包，直接中止，避免装出一个空模块还让人以为已经还原。
SKIPUNZIP=1
ui_print " "
ui_print "  这是给第三方 recovery 用的救砖包。"
ui_print "  手机能正常开机时，请到主模块的 WebUI 点「还原为原厂」。"
ui_print " "
abort "  已中止，未改动任何内容"
