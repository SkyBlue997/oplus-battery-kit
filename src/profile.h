/* 声明式补丁规则：解析、应用、还原、快照 */
#ifndef OBK_PROFILE_H
#define OBK_PROFILE_H

#include "common.h"
#include "dtbo.h"

typedef enum {
    OP_SET = 0,     /* 设置属性，属性不存在则创建，节点必须存在 */
    OP_SET_OPT,     /* 同上，但节点不存在时跳过   */
    OP_EACH,        /* 通配批量设置，仅改已存在的 */
    OP_RM,          /* 删除子节点，必须存在       */
    OP_RM_OPT,      /* 删除子节点，不存在则跳过   */
    OP_VERIFY,      /* 读回断言                   */
    OP_WITNESS,     /* 原厂内容不可能满足的断言，只用来识别分区是否被改过 */
    OP_READ         /* 读属性首个 cell 到变量     */
} op_kind;

typedef struct rule_op {
    op_kind         kind;
    char           *node_rel;   /* 冒号左侧子节点路径，可为 NULL */
    char           *name;       /* 属性名，或 rm 的节点路径      */
    char           *value;      /* 原始值文本                    */
    char           *var;        /* OP_READ 的变量名              */
    int             line;
    struct rule_op *next;
} rule_op;

typedef struct rule_target {
    char               *label;  /* &oplus_mms_gauge */
    char               *prefer; /* silicon_p_*      */
    char               *fixup;  /* __fixups__ 属性  */
    char               *match;  /* fixup 模式下需含的子节点 */
    rule_op            *ops;
    struct rule_target *next;
} rule_target;

typedef struct rule_sec {
    char        *id;
    char        *title;
    char        *desc;
    char        *warn;
    char        *def;        /* on | off | auto:<probe> */
    char        *devices;    /* 空格分隔的 glob，NULL 表示全部 */
    char        *handler;    /* runtime 段的处理器名 */
    char        *suggest;    /* 空格分隔的段 id */
    char        *requires_;
    char        *conflicts;
    int          force;      /* 强制段，不进菜单 */
    int          runtime;    /* kind runtime */
    int          witness;    /* 原厂镜像不可能已满足本段，满足即说明被改过 */
    int          reboot;
    rule_target *targets;
    struct rule_sec *next;
} rule_sec;

typedef struct {
    rule_sec *secs;
    char     *device;
} ruleset;

/* 解析：先 common.rule 再 <device>.rule，同名段以后者整段覆盖 */
ruleset *rules_load(const char *dir, const char *device);
void     rules_free(ruleset *rs);
rule_sec *rules_find(ruleset *rs, const char *id);
int       rules_applies(const rule_sec *s, const char *device);

/* ---------------- 快照 ---------------- */
typedef struct snap_item {
    int      entry;
    char    *path;
    char    *name;      /* 属性名；tree 条目为 NULL */
    uint8_t *data;      /* 属性原值或子树序列化；NULL 表示原本不存在 */
    size_t   len;
    int      is_tree;
    struct snap_item *next;
} snap_item;

typedef struct {
    char      *fingerprint;
    char      *device;
    char      *source;      /* live 分区 | stock 官方镜像 | backup 救砖备份 | dirty 已改过的分区 */
    uint64_t   partsize;
    int        entries;
    char     **ident;       /* 每个条目的身份摘要，旧格式快照没有，为 NULL */
    snap_item *items;
} snapshot;

snapshot *snap_new(const char *fp, const char *dev, const char *src,
                   uint64_t partsize, int entries);
void      snap_free(snapshot *s);
int       snap_save(const snapshot *s, const char *path);
snapshot *snap_load(const char *path);

/* 遍历全部规则，记录会被触碰的属性与子树原值 */
snapshot *prof_snapshot(ruleset *rs, dtbo_t *d, const char *fp,
                        const char *dev, const char *src, uint64_t partsize);

/* 条目身份：由根节点的机型、硬件版本等属性算出，与条目在容器里的排列顺序无关。
   不同系统版本的官方镜像，条目内容相同而顺序可能不同，不能按下标对应。 */
void prof_entry_ident(dtbo_t *d, int i, char out[33]);

/* 把快照写回 dtbo，恢复原厂基线。返回回写条数；-1 表示快照与该 dtbo 的条目对不上 */
int prof_restore_baseline(snapshot *s, dtbo_t *d);

/* 去掉根节点 model 上由本模块追加的标记，返回处理的条目数 */
int  prof_strip_marker(dtbo_t *d);
int  prof_has_marker(dtbo_t *d);
void prof_add_marker(dtbo_t *d);

/* 有 witness 断言成立，或带 witness 标记的段已全部成立，说明这份 dtbo 不是原厂内容 */
int prof_looks_modified(ruleset *rs, dtbo_t *d, const char *dev);

/* 按身份配对后逐条目比较内容（忽略 model 与属性、子节点的先后顺序），
   返回不同的条目数，-1 表示条目对不上 */
int prof_diff(dtbo_t *a, dtbo_t *b);

/* 应用某个段；返回 0 成功，>0 表示跳过（机型不适用/目标缺失） */
int prof_apply_section(rule_sec *sec, dtbo_t *d, buf_t *log);

/* 读回校验某个段的 verify 断言，全部通过返回 0 */
int prof_verify_section(rule_sec *sec, dtbo_t *d, buf_t *log);

/* 某段在这份 dtbo 上的状态 */
typedef enum { SEC_ABSENT = 0, SEC_INACTIVE, SEC_ACTIVE } sec_state;
sec_state prof_section_state(rule_sec *sec, dtbo_t *d);
#define prof_section_active(s, d) (prof_section_state((s), (d)) == SEC_ACTIVE)

#endif
