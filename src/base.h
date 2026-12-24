/* 原厂基线、救砖备份、镜像组装与写入 */
#ifndef OBK_BASE_H
#define OBK_BASE_H

#include "common.h"
#include "dtbo.h"
#include "detect.h"
#include "profile.h"

typedef struct {
    ruleset    *rs;
    const char *dev;     /* 规则文件名，例如 PJZ110 */
    char       *fp;      /* 系统指纹 */
    char       *slot;    /* _a / _b，非 A/B 机型为空串 */
    char       *part;    /* 分区路径 */
    buf_t       img;     /* 分区当前内容 */
    int         marked;  /* 带有本模块的标记 */
    int         dirty;   /* 内容不是原厂：带标记，或 witness 段已成立 */
} base_t;

/* 读入分区与规则。成功返回 EX_OK，失败已打印原因 */
int  base_open(base_t *b, const char *dev);
void base_close(base_t *b);

/* 建立当前系统版本的原厂快照。
 *   分区是原厂内容        -> 直接记录
 *   分区已被改过          -> 依次尝试：stock 指定的官方镜像、备份目录里同源的镜像、已有快照
 *   都不可用且 allow_dirty -> 以当前内容为基线，来源记为 dirty
 * 任何情况下都不会用已改过的内容覆盖可信快照。 */
int  base_snapshot(base_t *b, const char *stock, int allow_dirty);

/* 载入当前系统版本的快照；没有则在分区为原厂内容时自动建立（系统更新后即是如此） */
int  base_need_snapshot(base_t *b, snapshot **out);

/* 保证备份目录里有一份与当前系统版本对应的原厂镜像，并更新救砖说明与 restore.conf */
int  base_backup(base_t *b, char **path_out);
/* 找一份与当前分区同源的原厂镜像，逐条目核对内容。命中返回路径（需 free） */
char *base_find_backup(base_t *b, buf_t *out);

/* 固化 AVB 参数；src 可以是官方镜像，也可以是当前分区 */
int  base_cache_avb(const buf_t *src, const char *from, const char *fp);
/* 缓存缺失或来自旧系统版本时，用当前分区刷新 */
int  base_ensure_avb(base_t *b);

/* 按 AVB 模式把打包好的容器组装成整个分区大小的镜像 */
int  image_compose(avb_mode mode, const buf_t *packed, size_t partsize, buf_t *out);
/* 二次解析：组装后的镜像必须能重新解析，且逐条目与内存中的结果一致 */
int  image_recheck(const buf_t *image, dtbo_t *expect);
/* 写入分区并回读比对，不一致则用原内容恢复 */
int  image_commit(base_t *b, const buf_t *image);

#endif
