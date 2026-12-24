#!/system/bin/sh
# 删除模块只清理运行时状态。
# dtbo 是分区级修改，与模块挂载无关，卸载不会自动还原。
# 需要还原请在卸载前到 WebUI 点「还原为原厂」，或用 obk-restore.zip 回刷备份。
# 原厂快照与救砖备份特意保留，重装时还要用到。
rm -f /data/obk/service.log /data/obk/daemon.log /data/obk/daemon.pid /data/obk/last.out
