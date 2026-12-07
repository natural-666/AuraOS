// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 文件系统模块 v12.3：VFS / 内存 FS / 目录与文件操作
// ============================================================================

#include <stdint.h>

/* 模块总线注册（定义在文件末尾） */
int 文件系统模块注册总线(void);
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include "Aura内核唯一总契约头.h"  // 引用Aura调度引擎接口
#include "multiboot2.h"            // 引导契约：struct mb2_module（模块表的唯一定义处）

// ==================== 与Aura调度引擎的集成 ====================
// 与 Aura调度引擎 集成：I/O 可阻塞、异步完成唤醒等待任务、文件锁用调度器同步原语

// ==================== 常量定义 ====================
#define PATH_MAX            4096
#define NAME_MAX            255
#define FILESYSTEMS_MAX     32
#define SUPERBLOCKS_MAX     64
#define INODES_MAX          65536
#define DENTRIES_MAX        262144
#define FILES_MAX           65536
#define MOUNTS_MAX          64

#define BLOCK_SIZE          4096
#define BLOCK_SIZE_BITS     12

/* 单文件上限 32MB（内容整份放堆）：挡住 lseek 到天文数字后写 1 字节的放大分配，
   也让 kmalloc 的 size 始终有界。 */
#define AURA_FILE_MAX       (32u * 1024u * 1024u)

// ==================== 文件系统根 ====================
/* 目录树唯一真值源 = 引导器传入的 rootfs 包(HDPK1)：内核不持有目录名清单。
   只保留一个引导契约：根 inode 号（根 dentry 由 aura_fill_super 创建）。 */
#define ROOT_INO                    1       // / (根目录)
// 文件类型
#define S_IFMT              0170000     // 文件类型掩码
#define S_IFSOCK            0140000     // 套接字
#define S_IFLNK             0120000     // 符号链接
#define S_IFREG             0100000     // 普通文件
#define S_IFBLK             0060000     // 块设备
#define S_IFDIR             0040000     // 目录
#define S_IFCHR             0020000     // 字符设备
#define S_IFIFO             0010000     // FIFO

// 文件权限
#define S_ISUID             04000       // Set UID
#define S_ISGID             02000       // Set GID
#define S_ISVTX             01000       // Sticky bit
#define S_IRWXU             0700        // 用户权限
#define S_IRUSR             0400        // 用户读
#define S_IWUSR             0200        // 用户写
#define S_IXUSR             0100        // 用户执行
#define S_IRWXG             0070        // 组权限
#define S_IRGRP             0040        // 组读
#define S_IWGRP             0020        // 组写
#define S_IXGRP             0010        // 组执行
#define S_IRWXO             0007        // 其他权限
#define S_IROTH             0004        // 其他读
#define S_IWOTH             0002        // 其他写
#define S_IXOTH             0001        // 其他执行

// 打开文件标志
#define O_RDONLY            00000000
#define O_WRONLY            00000001
#define O_RDWR              00000002
#define O_CREAT             00000100
#define O_EXCL              00000200
#define O_NOCTTY            00000400
#define O_TRUNC             00001000
#define O_APPEND            00002000
#define O_NONBLOCK          00004000
#define O_DSYNC             00010000
#define O_FASYNC            00020000
#define O_DIRECT            00040000
#define O_LARGEFILE         00100000
#define O_DIRECTORY         00200000
#define O_NOFOLLOW          00400000
#define O_NOATIME           01000000
#define O_CLOEXEC           02000000

// 前向声明
struct super_block;
struct inode;
struct dentry;
struct file;
struct file_system_type;
struct vfsmount;
struct path;
struct qstr;
struct address_space;
struct address_space_operations;
struct inode_operations;
struct dentry_operations;
struct file_operations;
struct super_operations;
struct dir_context;

// ==================== 额外类型定义 (不在Aura内核唯一总契约头.h中) ====================
typedef uint64_t    sector_t;
typedef int64_t     time64_t;
#ifndef _SYS_TYPES_H
typedef uint64_t    blkcnt_t;
#endif
#ifndef __uid_t_defined
typedef uint32_t    uid_t;
#define __uid_t_defined
#endif
#ifndef __gid_t_defined
typedef uint32_t    gid_t;
#define __gid_t_defined
#endif
#ifndef __mode_t_defined
typedef uint32_t    mode_t;
#define __mode_t_defined
#endif

// hlist_node (哈希链表节点)
struct hlist_node {
    struct hlist_node *next, **pprev;
};

struct hlist_head {
    struct hlist_node *first;
};

// strtok_r 声明
extern char *strtok_r(char *str, const char *delim, char **saveptr);

// ==================== 字符串结构 ====================
struct qstr {
    const char      *name;
    uint32_t        len;
    uint32_t        hash;
};

// ==================== 路径结构 ====================
struct path {
    struct vfsmount *mnt;
    struct dentry   *dentry;
};

// ==================== 链表结构 ====================
// struct list_head 及相关宏/函数已在 Aura内核唯一总契约头.h 中定义

// ==================== 时间结构 ====================
#ifndef _STRUCT_TIMESPEC
struct timespec {
    time64_t    tv_sec;
    long        tv_nsec;
};
#define _STRUCT_TIMESPEC
#endif

// ==================== 磁盘枚举（统一根模型） ====================
/* 统一根下只有一个"盘"；保留 disk_get_count/disk_enum 供文件管理器视图，
   容量取实时内存统计。 */
extern uint64_t mem_get_total_bytes(void);
extern uint64_t mem_get_free_bytes(void);

// 获取磁盘数量（统一根: 恒为 1）
int disk_get_count(void) {
    return 1;
}

// 枚举所有磁盘（回调式，供应用层文件管理器"此电脑"视图使用）
typedef void (*disk_enum_cb_t)(const char *name, const char *label,
                                uint64_t total_size, uint64_t free_size,
                                bool is_system, void *arg);
void disk_enum(disk_enum_cb_t cb, void *arg) {
    if (!cb) return;
    cb("root", "系统盘", mem_get_total_bytes(), mem_get_free_bytes(), true, arg);
}

// 检查路径是否是旧盘符路径 (如 "1:/os") —— 仅作兼容别名，统一归一到 /
bool is_disk_path(const char *path) {
    if (path[0] >= '1' && path[0] <= '8' && path[1] == ':') {
        return true;
    }
    return false;
}

// 解析盘符路径: 盘符只是根目录的别名，sub_path 直接对应 / 下的相对路径
int parse_disk_path(const char *path, int *disk_num, const char **sub_path) {
    if (!is_disk_path(path)) return -1;

    *disk_num = path[0] - '0';

    // 跳过 "X:" 部分，剩余即根下相对路径（1:/os -> /os，1: -> /）
    if (path[1] == ':') {
        if (path[2] == '/' || path[2] == '\0') {
            *sub_path = path[2] ? path + 3 : "";
        } else {
            *sub_path = path + 2;
        }
    } else {
        *sub_path = "";
    }

    return 0;
}

// ==================== 超级块操作表 ====================
struct super_operations {
    struct inode *(*alloc_inode)(struct super_block *sb);
    void (*destroy_inode)(struct inode *);
    void (*dirty_inode)(struct inode *, int flags);
    int (*write_inode)(struct inode *, int);
    void (*drop_inode)(struct inode *);
    void (*evict_inode)(struct inode *);
    void (*put_super)(struct super_block *);
    int (*sync_fs)(struct super_block *sb, int wait);
    int (*statfs)(struct dentry *, struct kstatfs *);
    int (*remount_fs)(struct super_block *, int *, char *);
    void (*umount_begin)(struct super_block *);
};

// ==================== Inode操作表 ====================
struct inode_operations {
    struct dentry *(*lookup)(struct inode *, struct dentry *, unsigned int);
    int (*create)(struct inode *, struct dentry *, umode_t, bool);
    int (*link)(struct dentry *, struct inode *, struct dentry *);
    int (*unlink)(struct inode *, struct dentry *);
    int (*symlink)(struct inode *, struct dentry *, const char *);
    int (*mkdir)(struct inode *, struct dentry *, umode_t);
    int (*rmdir)(struct inode *, struct dentry *);
    int (*rename)(struct inode *, struct dentry *, struct inode *, struct dentry *, unsigned int);
    int (*permission)(struct inode *, int);
    int (*getattr)(const struct path *, struct kstat *, u32, unsigned int);
    int (*setattr)(struct dentry *, struct iattr *);
};

// ==================== Dentry操作表 ====================
struct dentry_operations {
    int (*d_revalidate)(struct dentry *, unsigned int);
    int (*d_hash)(const struct dentry *, struct qstr *);
    int (*d_compare)(const struct dentry *, unsigned int, const char *, const struct qstr *);
    int (*d_delete)(const struct dentry *);
    void (*d_release)(struct dentry *);
};

// ==================== 文件操作表 ====================
struct file_operations {
    loff_t (*llseek)(struct file *, loff_t, int);
    ssize_t (*read)(struct file *, char *, size_t, loff_t *);
    ssize_t (*write)(struct file *, const char *, size_t, loff_t *);
    int (*open)(struct inode *, struct file *);
    int (*release)(struct inode *, struct file *);
    int (*mmap)(struct file *, void *);
    int (*fsync)(struct file *, loff_t, loff_t, int);
    long (*ioctl)(struct file *, unsigned int, unsigned long);
    int (*iterate)(struct file *, struct dir_context *);
};

// ==================== 超级块 (struct super_block) ====================
struct super_block {
    struct list_head    s_list;
    dev_t               s_dev;
    unsigned char       s_blocksize_bits;
    unsigned long       s_blocksize;
    loff_t              s_maxbytes;
    struct file_system_type *s_type;
    const struct super_operations *s_op;
    unsigned long       s_flags;
    unsigned long       s_magic;
    struct dentry       *s_root;
    int                 s_count;
    atomic_int          s_active;
    void                *s_fs_info;
    time64_t            s_time_gran;
    char                s_id[32];
    struct list_head    s_inodes;
};

// ==================== 数据所有权 ====================
/* i_data 归属由注册方声明，不由扩展名/内容推断：
   OWNED=内核堆私有(可释放/可写)；BORROWED=外部缓冲且生命期长于 inode；
   SHARED=外部只读缓冲，经引用块共享(每个持有者 +1)。 */
enum vfs_data_own {
    VFS_DATA_OWNED    = 0,
    VFS_DATA_BORROWED = 1,
    VFS_DATA_SHARED   = 2,
};

/* ISO 预置文件登记表: 精确路径查找失败时据此重建条目,
   避免哈希链损坏让已注册文件永久不可达。
   容量【按需增长】: 能登记多少个文件由"包里有多少文件"决定, 不由内核常量决定;
   扩容失败如实报错, 不再静默丢弃第 N 个文件。 */
#define VFS_ISO_PATH  112
struct vfs_iso_file {
    char            path[VFS_ISO_PATH];
    const void     *data;
    uint32_t        len;
};
static struct vfs_iso_file *g_iso_files;
static int  g_iso_count;
static int  g_iso_cap;
static int  g_vfs_reviving;

static void iso_reg_add(const char *path, const void *data, uint32_t len) {
    if (!path || !path[0]) return;
    if (strlen(path) >= VFS_ISO_PATH) return;
    for (int i = 0; i < g_iso_count; i++)
        if (strcmp(g_iso_files[i].path, path) == 0) return;
    if (g_iso_count >= g_iso_cap) {
        int ncap = g_iso_cap ? g_iso_cap * 2 : 128;
        struct vfs_iso_file *n = (struct vfs_iso_file *)
            kmalloc((size_t)ncap * sizeof(*n), GFP_KERNEL);
        if (!n) {
            printk("VFS: ISO 登记表扩容失败(%d -> %d), 无法登记 %s\n",
                   g_iso_cap, ncap, path);
            return;
        }
        if (g_iso_files) {
            memcpy(n, g_iso_files, (size_t)g_iso_count * sizeof(*n));
            kfree(g_iso_files);
        }
        g_iso_files = n;
        g_iso_cap = ncap;
    }
    size_t n = strlen(path) + 1;
    memcpy(g_iso_files[g_iso_count].path, path, n);
    g_iso_files[g_iso_count].data = data;
    g_iso_files[g_iso_count].len = len;
    g_iso_count++;
}

struct vfs_borrow {
    int              used;
    const uint8_t   *base;
    uint32_t         size;
    atomic_int       ref;
};
/* 引用表存"指针"而非结构体本身: 结构体地址恒定(inode 里存的是它的地址),
   表可扩容。槽位释放后复用, 不 kfree —— 避免持有者读到已释放内存。 */
static struct vfs_borrow **g_borrows;
static int g_borrow_n;      /* 已分配槽位数 */
static int g_borrow_cap;    /* 指针表容量 */

/* 取一个空闲槽位(优先复用已释放的); 全部占用时扩容指针表。 */
static struct vfs_borrow *borrow_slot(void) {
    for (int i = 0; i < g_borrow_n; i++)
        if (g_borrows[i] && !g_borrows[i]->used) return g_borrows[i];
    if (g_borrow_n >= g_borrow_cap) {
        int ncap = g_borrow_cap ? g_borrow_cap * 2 : 64;
        struct vfs_borrow **t = (struct vfs_borrow **)
            kmalloc((size_t)ncap * sizeof(*t), GFP_KERNEL);
        if (!t) return NULL;
        if (g_borrows) {
            memcpy(t, g_borrows, (size_t)g_borrow_n * sizeof(*t));
            kfree(g_borrows);
        }
        g_borrows = t;
        g_borrow_cap = ncap;
    }
    struct vfs_borrow *b = (struct vfs_borrow *)kmalloc(sizeof(*b), GFP_KERNEL);
    if (!b) return NULL;
    atomic_init(&b->ref, 0);
    g_borrows[g_borrow_n++] = b;
    return b;
}

/* 取得(或新建)一块外部缓冲的引用; 供 inode 与内核消费者(fbcon)共同持有。 */
void *vfs_data_acquire(const void *base, uint32_t size) {
    if (!base || !size) return NULL;
    for (int i = 0; i < g_borrow_n; i++) {
        struct vfs_borrow *b = g_borrows[i];
        if (b && b->used && b->base == (const uint8_t *)base && b->size == size) {
            atomic_fetch_add(&b->ref, 1);
            return b;
        }
    }
    struct vfs_borrow *b = borrow_slot();
    if (!b) {
        /* 启动日志里这里会连续刷三行"分配失败"（三份字库
           各一次），读日志的人会当成真故障。实际是阶段2 的 display_font_init
           在 kmalloc 可用之前就来了：borrow_slot 要 kmalloc 两张表，
           必然拿不到。调用方对 NULL 本来就有降级路径（零拷贝直用模块
           内存），阶段8 还会重新装载字库并成功。
           所以这里只提示一次，并写清"为什么不是故障"，避免下次有人照着
           日志去修一个并不存在的问题。 */
        static int warned;
        if (!warned) {
            warned = 1;
            printk("VFS: 外部缓冲引用暂不可用(%u 字节)：启动早期堆未就绪，"
                   "本次跳过，阶段8 字库重载会成功\n", size);
        }
        return NULL;
    }
    b->used = 1;
    b->base = (const uint8_t *)base;
    b->size = size;
    atomic_init(&b->ref, 1);
    return b;
}

/* 归还一份引用; 归零后槽位可复用(缓冲本身不在此释放)。 */
void vfs_data_release(void *tok) {
    struct vfs_borrow *b = (struct vfs_borrow *)tok;
    if (!b || !b->used) return;
    if (atomic_fetch_sub(&b->ref, 1) == 1) {
        b->used = 0;
        b->base = NULL;
        b->size = 0;
    }
}

// ==================== Inode (struct inode) ====================
struct inode {
    umode_t             i_mode;
    uid_t               i_uid;
    gid_t               i_gid;
    unsigned int        i_flags;
    const struct inode_operations *i_op;
    struct super_block  *i_sb;
    unsigned long       i_ino;
    unsigned int        i_nlink;
    dev_t               i_rdev;
    loff_t              i_size;
    struct timespec     i_atime;
    struct timespec     i_mtime;
    struct timespec     i_ctime;
    spinlock_t          i_lock;
    unsigned short      i_bytes;
    u8                  i_blkbits;
    blkcnt_t            i_blocks;
    atomic_int          i_count;
    struct list_head    i_lru;
    struct list_head    i_sb_list;
    struct list_head    i_dentry;
    struct list_head    i_hash;
    struct address_space *i_mapping;
    void                *i_private;
    /* 普通文件内容缓冲（懒分配），独立于 i_private（devfs 设备信息用后者）。
       i_data_own 声明归属；SHARED 时 i_borrow 持引用。 */
    void                *i_data;
    size_t              i_data_cap;
    uint8_t             i_data_own;
    struct vfs_borrow   *i_borrow;
    /* 符号链接目标独立存放, 不再与文件内容共用 i_data。 */
    char                *i_link;
    uint32_t            i_link_cap;
    const struct file_operations *i_fop;
};

// ==================== Dentry (struct dentry) ====================
struct dentry {
    unsigned int        d_flags;
    struct qstr         d_name;
    struct inode        *d_inode;
    struct dentry       *d_parent;
    struct super_block  *d_sb;
    const struct dentry_operations *d_op;
    struct list_head    d_child;
    struct list_head    d_subdirs;
    struct list_head    d_alias;
    struct list_head    d_hash;
    atomic_int          d_count;
    void                *d_fsdata;
};

// ==================== 文件结构 (struct file) ====================
struct file {
    struct path         f_path;
    struct inode        *f_inode;
    const struct file_operations *f_op;
    atomic_int          f_count;
    unsigned int        f_flags;
    mode_t              f_mode;
    loff_t              f_pos;
    void                *private_data;
};

// ==================== 文件系统类型 ====================
struct file_system_type {
    const char          *name;
    int                 fs_flags;
    struct dentry *(*mount)(struct file_system_type *, int, const char *, void *);
    void (*kill_sb)(struct super_block *);
    struct file_system_type *next;
};

// ==================== 挂载结构 ====================
struct vfsmount {
    struct dentry       *mnt_root;
    struct super_block  *mnt_sb;
    int                 mnt_flags;
};

// ==================== 全局变量 ====================
static struct super_block *root_sb = NULL;
static struct dentry *root_dentry = NULL;
static struct inode *root_inode = NULL;

// Inode哈希表
#define INODE_HASH_SIZE     1024
static struct list_head inode_hashtable[INODE_HASH_SIZE];

// Dentry哈希表
#define DENTRY_HASH_SIZE    2048
static struct list_head dentry_hashtable[DENTRY_HASH_SIZE];

// ==================== 辅助函数 ====================

static inline unsigned int hash_string(const char *str) {
    unsigned int hash = 5381;
    int c;
    while ((c = *str++)) {
        hash = ((hash << 5) + hash) + c;
    }
    return hash;
}

static inline unsigned int hash_ino(ino_t ino) {
    return ino % INODE_HASH_SIZE;
}

static inline unsigned int hash_dentry(ino_t parent_ino, const char *name) {
    return (parent_ino * 31 + hash_string(name)) % DENTRY_HASH_SIZE;
}

/* 时间戳取真实值：来源为 time_rt.c（读 RTC + 单调时钟累加）。
   RTC 未就绪时保持 0，不伪造日期。 */
extern int time_get_now(int *ph, int *pm, int *ps);
extern int time_get_date(int *py, int *pm, int *pd);

static long long epoch_from_civil(int y, int mo, int d, int h, int mi, int s) {
    static const int mdays[13] = { 0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    long long days = 0;
    int yy, mm;
    for (yy = 1970; yy < y; yy++) {
        int leap = ((yy % 4 == 0 && yy % 100 != 0) || yy % 400 == 0);
        days += leap ? 366 : 365;
    }
    for (mm = 1; mm < mo && mm <= 12; mm++) {
        days += mdays[mm];
        if (mm == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) days++;
    }
    days += d - 1;
    return days * 86400LL + (long long)h * 3600 + (long long)mi * 60 + s;
}

static struct timespec current_time(void) {
    struct timespec ts;
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    ts.tv_nsec = 0;
    if (time_get_date(&y, &mo, &d) == 0 && time_get_now(&h, &mi, &s) == 0 &&
        y >= 1970 && mo >= 1 && mo <= 12 && d >= 1) {
        ts.tv_sec = epoch_from_civil(y, mo, d, h, mi, s);
    } else {
        ts.tv_sec = 0;          /* RTC 尚未就绪: 不伪造时间 */
    }
    return ts;
}

/* VFS 诊断防线：d_lookup 曾读 parent->d_inode 垃圾指针 → #GP/triple fault。
   四道只报警不刷屏：①dput(root_dentry) ②计数下溢拒绝二次释放
   ③d_lookup 入参校验 ④哈希链悬垂节点跳过/截断。
   合法指针三类：低半区 1MB~4GB、高半区 ≥AURA_HIGHHALF_OFFSET、
   physmap 窗口 [AURA_PHYSMAP_OFF, +LIMIT)（页池 4GB 后堆页可能落在 2–4GB，
   其内核虚拟地址在这个窗口里，漏了这一类会误判为"坏指针"）。
   本宏须在首次使用(iget)之前定义，故放在 Inode 管理之前。 */
#define VFS_PTR_OK(p)   ( \
    ((uintptr_t)(p) >= 0x100000UL && (uintptr_t)(p) < 0x100000000UL) || \
    ((uintptr_t)(p) >= AURA_HIGHHALF_OFFSET) || \
    ((uintptr_t)(p) >= AURA_PHYSMAP_OFF && \
     (uintptr_t)(p) <  AURA_PHYSMAP_OFF + AURA_PHYSMAP_LIMIT) \
)

// ==================== Inode管理 ====================

static struct inode *alloc_inode(struct super_block *sb) {
    struct inode *inode = kcalloc(1, sizeof(struct inode), GFP_KERNEL);
    if (!inode) return NULL;
    
    inode->i_sb = sb;
    inode->i_data_own = VFS_DATA_OWNED;   /* 默认内核堆自有; 借用由注册方显式声明 */
    atomic_init(&inode->i_count, 1);
    INIT_LIST_HEAD(&inode->i_lru);
    INIT_LIST_HEAD(&inode->i_sb_list);
    INIT_LIST_HEAD(&inode->i_dentry);
    INIT_LIST_HEAD(&inode->i_hash);   /* iget 直接 list_add，必须先自链 */
    
    return inode;
}

static void destroy_inode(struct inode *inode) {
    if (inode) {
        /* 只有自有数据才释放; 借用/共享数据只归还引用。 */
        if (inode->i_data && inode->i_data_own == VFS_DATA_OWNED)
            kfree(inode->i_data);
        if (inode->i_data_own == VFS_DATA_SHARED && inode->i_borrow)
            vfs_data_release(inode->i_borrow);
        kfree(inode->i_link);
        kfree(inode);
    }
}

/* ============================================================================
 * 【VFS 元数据锁】* 原实现：dentry/inode 的哈希链与 d_subdirs/d_alias 三条链表全是裸操作。
 * 引用计数虽然是原子的，但"链表插入/摘除"不是 —— 两核同时创建或删除同一个
 * 目录项，会把链表指针写成环：之后任意 lookup 在环里转（"某次 ls 之后整机卡死"），
 * 或 list_entry 取到已被释放的对象（UAF）。
 * 锁【可重入】（深度计数）：dput→iput、create_dentry→iget 等都是天然嵌套，
 * 非重入锁会在第一次嵌套就自死锁。持锁期间关中断，故深度只与本核有关。
 * 只罩住链表/哈希结构本身；磁盘 I/O、大块 memset 等长操作一律不在锁内。
 * ==========================================================================*/
static aura_spinlock_t g_vfs_meta_lock;
static int g_vfs_meta_depth;
static unsigned long g_vfs_meta_flags;

static inline void vfs_meta_enter(void) {
    unsigned long f;
    __asm__ __volatile__("pushfq\n\tpopq %0\n\tcli" : "=r"(f) : : "memory");
    if (g_vfs_meta_depth++ == 0) {
        g_vfs_meta_flags = f;
        aura_spin_lock_irqsave(&g_vfs_meta_lock);   /* 互斥；关中断已在上方完成 */
    }
}
static inline void vfs_meta_leave(void) {
    if (g_vfs_meta_depth > 0 && --g_vfs_meta_depth == 0)
        aura_spin_unlock_irqrestore(&g_vfs_meta_lock, g_vfs_meta_flags);
}

/* 长跳（异常隔离/强杀）收口：强制清锁并复位嵌套深度。
   只允许在"抛弃当前执行流"的路径调用 —— 正常路径必须走 vfs_meta_leave。 */
void vfs_meta_abort(void) {
    g_vfs_meta_depth = 0;
    __atomic_store_n(&g_vfs_meta_lock.locked, 0, __ATOMIC_RELEASE);
}

struct inode *iget(struct super_block *sb, ino_t ino) {
    unsigned int hash = hash_ino(ino);
    struct inode *inode;
    
    /* 与 d_lookup 同款防线：inode 链被踩坏时遇到非法节点即中止，避免 #GP。 */
    list_for_each_entry(inode, &inode_hashtable[hash], i_hash) {
        if (!VFS_PTR_OK(inode)) {
            printk("[VFS-损坏] inode 哈希表[%u]含非法节点 %p —— 遍历中止\n",
                   hash, (void *)inode);
            break;
        }
        if (inode->i_ino == ino && inode->i_sb == sb) {
            atomic_fetch_add(&inode->i_count, 1);
            return inode;
        }
    }
    
    inode = alloc_inode(sb);
    if (!inode) return NULL;
    
    inode->i_ino = ino;
    inode->i_atime = inode->i_mtime = inode->i_ctime = current_time();
    
    vfs_meta_enter();
    list_add(&inode->i_hash, &inode_hashtable[hash]);
    vfs_meta_leave();

    return inode;
}

void iput(struct inode *inode) {
    if (!inode) return;

    if (atomic_fetch_sub(&inode->i_count, 1) == 1) {
        vfs_meta_enter();
        list_del(&inode->i_hash);
        vfs_meta_leave();
        destroy_inode(inode);
    }
}

// ==================== Dentry管理 ====================

static struct dentry *alloc_dentry(struct dentry *parent, const struct qstr *name) {
    struct dentry *dentry = kcalloc(1, sizeof(struct dentry), GFP_KERNEL);
    if (!dentry) return NULL;
    
    dentry->d_name = *name;
    dentry->d_parent = parent;
    dentry->d_sb = parent ? parent->d_sb : NULL;
    atomic_init(&dentry->d_count, 1);
    INIT_LIST_HEAD(&dentry->d_subdirs);
    INIT_LIST_HEAD(&dentry->d_alias);
    
    return dentry;
}

/* 最近一次 dentry 释放现场（名字拷出，因原内存随即 kfree） */
static char  g_vfs_last_freed_name[48] = "(无)";
static void *g_vfs_last_freed_addr   = NULL;
static void *g_vfs_last_freed_caller = NULL;

struct dentry *d_lookup(struct dentry *parent, const struct qstr *name) {
    /* parent/d_inode 可能为空（根、devfs 根）；非法指针解引用会 #GP，故先校验。 */
    if (parent) {
        if (!VFS_PTR_OK(parent)) {
            printk("[VFS-损坏] d_lookup parent 非法=%p name=\"%s\" caller=%p (最近释放=\"%s\"@%p)\n",
                   (void *)parent, name ? name->name : "?",
                   __builtin_return_address(0), g_vfs_last_freed_name, g_vfs_last_freed_addr);
            return NULL;
        }
        struct inode *pi = parent->d_inode;
        if (pi && !VFS_PTR_OK(pi)) {
            printk("[VFS-损坏] d_lookup parent=%p(名=\"%s\") 的 d_inode 非法=%p caller=%p"
                   " 最近释放=\"%s\"@%p by %p\n",
                   (void *)parent, parent->d_name.name ? parent->d_name.name : "?",
                   (void *)pi, __builtin_return_address(0),
                   g_vfs_last_freed_name, g_vfs_last_freed_addr, g_vfs_last_freed_caller);
            return NULL;
        }
    }

    ino_t pino = (parent && parent->d_inode) ? parent->d_inode->i_ino : 0;
    unsigned int hash = hash_dentry(pino, name->name);
    struct dentry *dentry;
    
    /* 手写遍历：需要记住前驱才能把断链从桶里摘掉，且防环（宏遍历会死循环）。 */
    struct list_head *head = &dentry_hashtable[hash];
    struct list_head *pos = head->next;
    int guard = 0;
    while (pos != head && guard++ < 65536) {
        dentry = list_entry(pos, struct dentry, d_hash);
        /* 节点校验：残留已回收节点则中止遍历并自愈 */
        if (!VFS_PTR_OK(dentry) || !VFS_PTR_OK(dentry->d_name.name)) {
            printk("[VFS-损坏] 哈希表[%u]含非法节点 %p (name=%p) —— 遍历中止\n",
                   hash, (void *)dentry,
                   (void *)(dentry && VFS_PTR_OK(dentry) ? dentry->d_name.name : NULL));
            /* 自愈：在损坏节点前截断，只改前驱 next 与桶 prev，不触碰该节点。
               代价是该桶后续条目暂时查不到，但不会拖死整条路径解析。 */
            pos->prev->next = head;
            head->prev = pos->prev;
            break;
        }
        if (dentry->d_parent == parent && 
            dentry->d_name.len == name->len &&
            memcmp(dentry->d_name.name, name->name, name->len) == 0) {
            int oc = atomic_load(&dentry->d_count);
            if (oc <= 0) {   /* 已逻辑释放却仍在哈希表: 跳过并报警 */
                printk("[VFS-损坏] 哈希表命中已释放节点 %p (count=%d 名=\"%s\") —— 跳过\n",
                       (void *)dentry, oc, dentry->d_name.name);
                pos = pos->next;
                continue;
            }
            atomic_fetch_add(&dentry->d_count, 1);
            return dentry;
        }
        pos = pos->next;
    }
    
    return NULL;
}

void dput(struct dentry *dentry) {
    if (!dentry) return;

    vfs_meta_enter();   /* 整段"减计数 + 摘三条链 + 释放"必须原子 */

    /* 根目录只保护"树上最后一份引用"。lookup_path 统一返回持有引用后，根的临时
       引用 dget/dput 是合法配对（count>1 时正常归还）；只有会把根减到 0 的归还
       （即错误地消耗了树上那一份）才拦截报警。 */
    if (dentry == root_dentry && atomic_load(&dentry->d_count) <= 1) {
        printk("[VFS-严重] root_dentry 被 dput 至树引用! (借用引用被错误归还) caller=%p 名=\"%s\"\n",
               __builtin_return_address(0),
               root_dentry->d_name.name ? root_dentry->d_name.name : "?");
        vfs_meta_leave();
        return;
    }

    int old = atomic_fetch_sub(&dentry->d_count, 1);
    /* 引用计数下溢 = 重复释放：拒绝继续，否则会对已回收内存写链表造成级联破坏。 */
    if (old <= 0) {
        printk("[VFS-严重] dput 计数下溢 old=%d dentry=%p 名=\"%s\" caller=%p\n",
               old, (void *)dentry,
               VFS_PTR_OK(dentry) && dentry->d_name.name ? dentry->d_name.name : "?",
               __builtin_return_address(0));
        vfs_meta_leave();
        return;
    }

    if (old == 1) {
        /* 记录释放现场(名字拷出——原内存马上 kfree) */
        if (VFS_PTR_OK(dentry) && dentry->d_name.name) {
            int i = 0;
            for (; i < (int)sizeof(g_vfs_last_freed_name) - 1 && dentry->d_name.name[i]; i++)
                g_vfs_last_freed_name[i] = dentry->d_name.name[i];
            g_vfs_last_freed_name[i] = '\0';
        } else {
            const char *z = "(无效名)";
            int i = 0; while (z[i] && i < (int)sizeof(g_vfs_last_freed_name) - 1) { g_vfs_last_freed_name[i] = z[i]; i++; }
            g_vfs_last_freed_name[i] = '\0';
        }
        g_vfs_last_freed_addr   = dentry;
        g_vfs_last_freed_caller = __builtin_return_address(0);

        if (dentry->d_inode) {
            list_del(&dentry->d_alias);
            iput(dentry->d_inode);
        }
        list_del(&dentry->d_hash);
        list_del(&dentry->d_child);
        kfree((void*)dentry->d_name.name);
        kfree(dentry);
    }
    vfs_meta_leave();
}

// ==================== 创建目录结构的辅助函数 ====================

/* 须先声明：fops 表定义在本函数之后。不设置 i_fop 会让 sys_open 打开的文件
   read/write 全走 NULL 返回 0。 */
static const struct file_operations aura_file_fops;
static const struct file_operations aura_dir_fops;

static struct dentry *create_dentry(struct super_block *sb, struct dentry *parent,
                                     const char *name, ino_t ino, umode_t mode) {
    struct qstr qname;
    struct dentry *dentry;
    struct inode *inode;
    
    qname.name = strdup(name);
    if (!qname.name) return NULL;
    qname.len = strlen(name);
    qname.hash = hash_string(name);
    
    /* 【同名创建原子化】原来"先 d_lookup 再插入"分两次进锁：
       两核同时创建同名项都会查空，于是各插入一条同名 dentry —— 目录里出现两个
       同名项、两个不同 ino，之后 unlink 只摘掉一条，另一条永久残留，已打开的
       fd 还可能指向被摘掉的那条。整段 lookup→insert 必须原子。 */
    vfs_meta_enter();
    dentry = d_lookup(parent, &qname);
    if (dentry) {
        /* 已存在：释放本次 strdup 副本，否则每重复创建一次泄漏一份 name。 */
        kfree((void *)qname.name);
        vfs_meta_leave();
        return dentry;
    }

    dentry = alloc_dentry(parent, &qname);
    if (!dentry) {
        kfree((void*)qname.name);
        vfs_meta_leave();
        return NULL;
    }

    inode = iget(sb, ino);
    if (!inode) {
        kfree(dentry);
        kfree((void*)qname.name);
        vfs_meta_leave();
        return NULL;
    }

    inode->i_mode = mode;
    inode->i_uid = 0;
    inode->i_gid = 0;
    inode->i_nlink = S_ISDIR(mode) ? 2 : 1;
    inode->i_size = S_ISDIR(mode) ? BLOCK_SIZE : 0;
    inode->i_atime = inode->i_mtime = inode->i_ctime = current_time();
    /* 绑定文件操作表：目录 iterate，普通文件 read/write */
    inode->i_fop = S_ISDIR(mode) ? &aura_dir_fops : &aura_file_fops;

    dentry->d_inode = inode;
    /* 三条链表必须一起入链：中途被并发 lookup 命中，会拿到"只有一半链接"
       的目录项（能被找到但不在父目录里），后续 unlink 直接写坏链表。 */
    list_add(&dentry->d_alias, &inode->i_dentry);

    if (parent) {
        list_add_tail(&dentry->d_child, &parent->d_subdirs);
    }

    ino_t pino = (parent && parent->d_inode) ? parent->d_inode->i_ino : 0;
    unsigned int hash = hash_dentry(pino, name);
    list_add(&dentry->d_hash, &dentry_hashtable[hash]);
    vfs_meta_leave();

    return dentry;
}

// ==================== 超级块操作 ====================

static struct inode *aura_alloc_inode(struct super_block *sb) {
    return alloc_inode(sb);
}

static void aura_destroy_inode(struct inode *inode) {
    destroy_inode(inode);
}

static const struct super_operations aura_sops = {
    .alloc_inode     = aura_alloc_inode,
    .destroy_inode   = aura_destroy_inode,
};

// ==================== 文件系统挂载 ====================

static int aura_fill_super(struct super_block *sb, void *data, int silent) {
    struct inode *root_inode;
    (void)data;                  /* 内存 FS 无挂载数据/静默标志需求，保留 ABI 形参 */
    (void)silent;

    sb->s_blocksize = BLOCK_SIZE;
    sb->s_blocksize_bits = BLOCK_SIZE_BITS;
    sb->s_magic = 0x4348414F;  // "CHAO"
    sb->s_op = &aura_sops;
    sb->s_time_gran = 1;
    
    root_inode = iget(sb, ROOT_INO);
    if (!root_inode) return -ENOMEM;
    
    root_inode->i_mode = S_IFDIR | 0755;
    root_inode->i_uid = 0;
    root_inode->i_gid = 0;
    root_inode->i_nlink = 2;
    root_inode->i_size = BLOCK_SIZE;
    root_inode->i_fop = &aura_dir_fops;   /* 根目录可 iterate */
    root_inode->i_atime = root_inode->i_mtime = root_inode->i_ctime = current_time();
    
    /* 名字必须 strdup：dput 会无条件 kfree(d_name.name)，字面量会被 free 崩溃。 */
    struct qstr root_qname = { "/", 1, hash_string("/") };
    root_qname.name = strdup("/");
    if (!root_qname.name) {
        iput(root_inode);
        return -ENOMEM;
    }
    root_dentry = alloc_dentry(NULL, &root_qname);
    if (!root_dentry) {
        kfree((void *)root_qname.name);
        iput(root_inode);
        return -ENOMEM;
    }
    root_dentry->d_inode = root_inode;
    root_dentry->d_sb = sb;
    list_add(&root_dentry->d_alias, &root_inode->i_dentry);
    
    sb->s_root = root_dentry;

    /* 目录树不在这里建：根下的一切由引导器传入的模块(普通文件或 .pack 包)
       在 install_iso_apps() 中按各自 cmdline 路径逐级落入(register_pack_tree)。
       内核只保证根 dentry 存在 —— 与 Linux 一致：树由根文件系统的内容决定。 */
    return 0;
}

static struct dentry *aura_mount(struct file_system_type *fs_type,
                                  int flags, const char *dev_name, void *data) {
    struct super_block *sb;
    int err;
    (void)dev_name;              /* 内存 FS 不依赖设备名，保留 ABI 形参 */

    sb = kcalloc(1, sizeof(struct super_block), GFP_KERNEL);
    if (!sb) return NULL;
    
    INIT_LIST_HEAD(&sb->s_list);
    INIT_LIST_HEAD(&sb->s_inodes);
    sb->s_type = fs_type;
    sb->s_flags = flags;
    
    err = aura_fill_super(sb, data, flags & 0x01);
    if (err) {
        kfree(sb);
        return NULL;
    }
    
    root_sb = sb;
    return sb->s_root;
}

static void aura_kill_sb(struct super_block *sb) {
    if (sb) {
        kfree(sb);
    }
}

static struct file_system_type aura_fs_type = {
    .name       = "aurafs",
    .mount      = aura_mount,
    .kill_sb    = aura_kill_sb,
};

// ==================== 路径查找 ====================

/* 取一个 dentry 引用（空指针原样返回）。与 dput 成对使用。 */
static inline struct dentry *dget(struct dentry *d)
{
    if (d) atomic_fetch_add(&d->d_count, 1);
    return d;
}

/* strtok_r 的 saveptr 之后是否还有路径段（用于判断"当前段是不是最后一段"） */
static int path_has_more(const char *p)
{
    while (p && *p == '/') p++;
    return p && *p != '\0';
}

/* 末段是否为 "."/".."：删除/重命名前拒绝，防 rmdir("a/..") 误删整棵上级树。 */
static int path_last_is_dot(const char *p)
{
    if (!p) return 0;
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') n--;
    size_t i = n;
    while (i > 0 && p[i - 1] != '/') i--;
    size_t l = n - i;
    return (l == 1 && p[i] == '.') ||
           (l == 2 && p[i] == '.' && p[i + 1] == '.');
}

/* 路径解析核心。follow_last=0 不跟随末段链接（unlink/rmdir/rename 语义）；
   为 1 时跟随（open/stat/chmod）。 */
static int vfs_iso_revive(const char *path);

/* 【稳定性】符号链接必须用【整条路径共享】的跳数预算，不能每层各数 8 次：
   原来每层递归都从 hop=0 重新数, 互指链接(/a→/b, /b→/a)会展开 8^8 层,
   直接打爆 16KB 内核栈。budget 是递归共享的总预算。 */
static struct dentry *lookup_path_ex_b(struct dentry *base, const char *path,
                                       int follow_last, int budget) {
    struct dentry *dentry = base;
    char *path_copy, *token, *saveptr;
    /* dentry 是否持有引用(d_lookup/dget 为 +1)；换节点前必须归还，取用/归还成对。
       契约：本函数返回即持有 +1（根目录也 dget），调用方无条件 dput 归还。 */
    int owned = 0;

    if (!path || !*path) return dget(base);
    
    // 旧盘符路径(如 "1:/系统")是根的别名，归一到 / 下查找
    if (is_disk_path(path)) {
        int disk_num;
        const char *sub_path;
        if (parse_disk_path(path, &disk_num, &sub_path) == 0) {
            if (*sub_path == '\0') {
                return dget(root_dentry);
            }
            dentry = root_dentry;
            path_copy = strdup(sub_path);
        } else {
            return NULL;
        }
    } else {
        path_copy = strdup(path);
    }
    
    if (!path_copy) return NULL;

    token = strtok_r(path_copy, "/", &saveptr);
    while (token && dentry) {
        /* ".." 返回父目录，不越过根。 */
        if (strcmp(token, "..") == 0) {
            if (dentry != root_dentry && dentry->d_parent) {
                struct dentry *nd = dentry->d_parent;
                if (owned) { dput(dentry); owned = 0; }   /* 归还被丢弃的节点 */
                /* 父目录持有引用后返回（根也 dget）：调用方无条件 dput 才配对，
                   否则 "a/.." 的 rmdir 会减掉树上那一份 → 悬垂。 */
                dentry = dget(nd);
                owned = 1;
            }
            token = strtok_r(NULL, "/", &saveptr);
            continue;
        }
        /* "." 跳过 */
        if (strcmp(token, ".") == 0) {
            token = strtok_r(NULL, "/", &saveptr);
            continue;
        }

        struct qstr qname = {
            .name = token,
            .len = strlen(token),
            .hash = hash_string(token)
        };

        /* 末段判定：决定是否跟随符号链接 */
        int is_last = !path_has_more(saveptr);

        struct dentry *nextd = d_lookup(dentry, &qname);   /* +1 */
        if (owned) { dput(dentry); owned = 0; }            /* 归还上一步的引用 */
        dentry = nextd;
        owned = (nextd != NULL);
        /* 符号链接跟随：最多 8 跳防环，目标按根路径解析。 */
        if (follow_last || !is_last) {
            for (int hop = 0; dentry && hop < 8 && budget > 0; hop++, budget--) {
                if (!dentry->d_inode || !S_ISLNK(dentry->d_inode->i_mode)) break;
                const char *tgt = dentry->d_inode->i_link;
                if (!tgt || !tgt[0]) break;
                struct dentry *nd = lookup_path_ex_b(root_dentry, tgt, 1, budget - 1);  /* +1 */
                if (owned) { dput(dentry); owned = 0; }
                if (!nd) { dentry = NULL; break; }
                dentry = nd;
                owned = 1;
            }
        }
        token = strtok_r(NULL, "/", &saveptr);
    }

    kfree(path_copy);
    if (!dentry && base == root_dentry && !g_vfs_reviving) {
        g_vfs_reviving = 1;
        if (vfs_iso_revive(path) == 0) {
            dentry = lookup_path_ex_b(base, path, follow_last, budget);   /* 返回持有 +1 */
            owned = (dentry != NULL);
        }
        g_vfs_reviving = 0;
    }
    /* P1-18: 删除"按末段名跨目录兜底"。原 vfs_find_leaf 在全树搜同名叶子，会使
       unlink("/a/f") 命中 /b/f —— 路径解析失败必须如实返回 NULL(ENOENT)。
       上面的 vfs_iso_revive 是按原路径精确重建，不跨目录，保留。 */
    /* 统一契约：返回即持有 +1。无组件路径("/"、"1:"、纯 "." 等)落在借用的 base/根上，
       这里补一次 dget，使调用方可无条件 dput。 */
    if (dentry && !owned) dentry = dget(dentry);
    return dentry;
}

/* 兼容入口：原有 3 参调用点不变，统一给 32 跳总预算。 */
static struct dentry *lookup_path_ex(struct dentry *base, const char *path, int follow_last) {
    return lookup_path_ex_b(base, path, follow_last, 32);
}

/* 公开入口：跟随末段符号链接（open/stat/chmod 等语义）。 */
struct dentry *lookup_path(struct dentry *base, const char *path) {
    return lookup_path_ex(base, path, 1);
}

// ==================== 运行时目录/列举 API（终端模块接入） ====================

/* 运行时动态 inode 号分配（终端"创建目录"命令新建的目录） */
static ino_t g_next_dyn_ino = 500;

/* 创建目录（终端"创建目录"命令的真实实现）
   路径为无盘符绝对路径（如 /us/管理员账户/111）。
   返回: 0 成功 / -1 失败 / -2 目录已存在 */
int sys_mkdir(const char *path) {
    if (!path || !*path) return -1;

    char *copy = strdup(path);
    if (!copy) return -1;

    /* 去掉尾部 '/'（根目录除外） */
    size_t n = strlen(copy);
    while (n > 1 && copy[n - 1] == '/') copy[--n] = '\0';

    char *slash = strrchr(copy, '/');
    char *name = slash ? slash + 1 : copy;
    if (!name[0]) { kfree(copy); return -1; }

    struct dentry *parent;
    if (slash) {
        if (slash == copy) {
            parent = dget(root_dentry);    /* "/xxx" → 根下（持有引用，与 lookup 一致） */
        } else {
            *slash = '\0';
            parent = lookup_path(root_dentry, copy);
        }
    } else {
        parent = dget(root_dentry);        /* 纯名字 → 根下 */
    }
    if (!parent) { kfree(copy); return -1; }

    ino_t ino = g_next_dyn_ino++;
    struct dentry *d = create_dentry(parent->d_sb, parent, name, ino, S_IFDIR | 0755);
    if (!d) { g_next_dyn_ino--; dput(parent); kfree(copy); return -1; }
    if (d->d_inode && d->d_inode->i_ino != ino) {
        g_next_dyn_ino--;                  /* create_dentry 命中已有目录，未新建 */
        dput(d);                           /* 【稳定性】命中路径返回的是 d_lookup 的 +1,
                                              漏它还回去 → 该目录永久无法回收 */
        dput(parent);
        kfree(copy);
        return -2;
    }
    /* 归还 parent 的 +1（根也 dget 过），否则子目录 count 只增不减，卸载时无法归零。 */
    dput(parent);
    kfree(copy);
    return 0;
}

/* 创建空文件（桌面快捷方式/终端 touch）。
   mode=S_IFREG → create_dentry 绑定 aura_file_fops。
   返回: 0 新建成功 / -1 失败 / -2 已存在 */
int sys_create_file(const char *path) {
    if (!path || !*path) return -1;

    char *copy = strdup(path);
    if (!copy) return -1;

    size_t n = strlen(copy);
    while (n > 1 && copy[n - 1] == '/') copy[--n] = '\0';

    char *slash = strrchr(copy, '/');
    char *name = slash ? slash + 1 : copy;
    if (!name[0]) { kfree(copy); return -1; }

    struct dentry *parent;
    if (slash) {
        if (slash == copy) {
            parent = dget(root_dentry);
        } else {
            *slash = '\0';
            parent = lookup_path(root_dentry, copy);
        }
    } else {
        parent = dget(root_dentry);
    }
    if (!parent) { kfree(copy); return -1; }

    ino_t ino = g_next_dyn_ino++;
    struct dentry *d = create_dentry(parent->d_sb, parent, name, ino, S_IFREG | 0644);
    if (!d) { g_next_dyn_ino--; dput(parent); kfree(copy); return -1; }
    if (d->d_inode && d->d_inode->i_ino != ino) {
        g_next_dyn_ino--;                  /* 已存在 */
        dput(d);                           /* 同上: 归还 d_lookup 的 +1, 否则每次 touch 泄一份 */
        dput(parent);
        kfree(copy);
        return -2;
    }
    dput(parent);
    kfree(copy);
    return 0;
}

/* 列出目录内容（终端"列举"命令的真实实现）
   返回: 0 成功（对每个子项调用 cb）/ -1 失败 */
int sys_listdir(const char *path, void (*cb)(const char *name, bool is_dir, void *arg),
                void *arg) {
    if (!path || !cb) return -1;
    struct dentry *d = lookup_path(root_dentry, path);
    if (!d || !d->d_inode) return -1;
    /* 非目录返回失败 */
    if (!S_ISDIR(d->d_inode->i_mode)) {
        dput(d);
        return -1;
    }
    unsigned long __guard = 0;   /* 探针：计数防死循环 */
    bool aborted = false;
    bool truncated = false;
    /* cb 是调用方的用户代码（终端列举回调内部逐字符 printf 画屏），绝不能
       在 cli + 全局 vfs_meta 自旋锁内调用：一次 ls 会把整屏输出压在 IF=0 区内，
       本核丢时钟/键盘中断，其它核的 VFS 写侧（create/dput/iput）在关中断下空转。
       改为「锁内只做有界快照，放锁后逐条回调」。
       为什么用快照而不是 dget 当前项：cb 允许边列边删（文件管理器/终端），
       即使 dget 了当前项，预取的 next 仍可能被 cb 删掉而变成野指针；快照把
       (name,is_dir) 拷成值，cb 删任何项都不会让已拷出的名字失效。
       为什么上限是 64 而不是原来的 4096：本内核任务栈只有 32KB（裸机栈容量），
       4096*64B≈260KB、256*64B=16KB 都会爆栈，故只取 64 条（约 4KB）；超出部分
       只告警不列举——这是有界快照，宁可少列也不冒爆栈风险。名字按定长截断，
       不再为每个条目单独 strdup，避免在锁内做可失败的分配。 */
    enum { SYS_LISTDIR_SNAP = 64 };
    struct listdir_snap {
        char name[64];          /* 最长 63 字符 + '\0'，超长名字截断 */
        bool is_dir;
    };
    struct listdir_snap snap[SYS_LISTDIR_SNAP];
    int snap_n = 0;
    vfs_meta_enter();
    struct list_head *pos = d->d_subdirs.next;
    while (pos != &d->d_subdirs) {
        struct list_head *next = pos->next;   /* 先保存：遍历期间链表仍可能被写侧改动 */
        struct dentry *child = list_entry(pos, struct dentry, d_child);
        if (++__guard > 4096) {  /* 目录子树链表疑似损坏（防无声死循环） */
            aborted = true;
            break;
        }
        if (snap_n >= SYS_LISTDIR_SNAP) {  /* 有界快照已满，剩余条目不再列举 */
            truncated = true;
            break;
        }
        bool is_dir = child->d_inode && S_ISDIR(child->d_inode->i_mode);
        /* 锁内只做定长拷贝：d_name.name 是 dentry 内部缓冲，出锁后可能随 dput
           一起释放，必须在持锁期间拷成值。 */
        const char *nm = child->d_name.name ? child->d_name.name : "";
        size_t nl = strlen(nm);
        if (nl > sizeof(snap[0].name) - 1) nl = sizeof(snap[0].name) - 1;
        memcpy(snap[snap_n].name, nm, nl);
        snap[snap_n].name[nl] = '\0';
        snap[snap_n].is_dir = is_dir;
        snap_n++;
        pos = next;
    }
    vfs_meta_leave();
    /* 放锁之后再逐条回调：cb 可能同步画屏、睡眠或删除条目，只有在锁外执行才不会
       把用户代码关在 IF=0 的自旋锁里；快照已消除「cb 删当前项后读到已释放链表」。 */
    for (int i = 0; i < snap_n; i++)
        cb(snap[i].name, snap[i].is_dir, arg);
    /* 告警放在放锁之后：printk 走串口同步阻塞，不宜在持锁期间打。 */
    if (aborted)
        printk("[FS] sys_listdir 遍历疑似死循环 path=%s 计数>4096, 中止\n", path);
    if (truncated)
        printk("[FS] sys_listdir 目录条目过多 path=%s 仅列举前 %d 条（有界快照，防爆栈）\n",
               path, (int)SYS_LISTDIR_SNAP);
    /* 成功路径不打日志：串口 printk 同步阻塞，每次列举都打会让文件管理器卡顿。
       仅保留上方异常告警。 */
    (void)__guard;
    /* 释放 lookup_path 的 +1 */
    dput(d);
    return 0;
}

/* ====================  挂载(磁盘目录 → VFS 投影) ====================
   挂载时刻把磁盘目录树读入内存，投影为真实 dentry 树（只读快照）。 */

/* 依赖磁盘FAT API(定义于 磁盘FAT.c) */
extern int disk_is_mounted(void);
extern int disk_listdir(const char *path,
                        void (*cb)(const char *name, bool is_dir, uint32_t size, void *arg),
                        void *arg);
extern int disk_read_file(const char *path, void *buf, uint32_t max, uint32_t *out_size);

#define VFS_MOUNT_MAX   8
#define VFS_PROJ_FMAX   256
#define VFS_PROJ_FSIZE  (256u * 1024u)
#define VFS_PROJ_TSIZE  (2u * 1024u * 1024u)
#define VFS_PROJ_DEPTH  4

struct vfs_mount_rec {
    int   used;
    char  vpath[128];                        /* VFS 挂载点 */
    char  dpath[128];                        /* 磁盘内根路径 */
    struct dentry *point;                    /* 挂载点 dentry */
    struct dentry *created[VFS_PROJ_FMAX];   /* 本挂载创建的 dentry(卸载时逆序释放) */
    int   created_n;
};
static struct vfs_mount_rec g_vmounts[VFS_MOUNT_MAX];

struct vfs_proj {
    struct vfs_mount_rec *rec;
    struct dentry        *parent;
    char                  base[192];         /* 磁盘内当前路径 */
    int                   depth;
    unsigned int          total;             /* 已载入字节 */
};

static void vfs_proj_cb(const char *name, bool is_dir, uint32_t size, void *arg) {
    struct vfs_proj *c = (struct vfs_proj *)arg;
    if (!c || !name) return;
    if (c->rec->created_n >= VFS_PROJ_FMAX) return;
    char child[256];
    size_t bl = strlen(c->base);
    snprintf(child, sizeof(child), "%s%s%s", c->base,
             (bl > 0 && c->base[bl - 1] == '/') ? "" : "/", name);
    ino_t ino = g_next_dyn_ino++;
    if (is_dir) {
        if (c->depth >= VFS_PROJ_DEPTH) return;
        struct dentry *d = create_dentry(c->parent->d_sb, c->parent, name, ino, S_IFDIR | 0755);
        if (!d || !d->d_inode || d->d_inode->i_ino != ino) {
            g_next_dyn_ino--;
            if (d) dput(d);                  /* 命中已有同名项: 归还 d_lookup 的引用, 不记账 */
            return;
        }
        c->rec->created[c->rec->created_n++] = d;
        struct vfs_proj sub;
        sub.rec = c->rec;
        sub.parent = d;
        snprintf(sub.base, sizeof(sub.base), "%s", child);
        sub.depth = c->depth + 1;
        sub.total = c->total;
        disk_listdir(child, vfs_proj_cb, &sub);
        c->total = sub.total;
    } else {
        if (size > VFS_PROJ_FSIZE) return;
        if (c->total + size > VFS_PROJ_TSIZE) return;
        void *buf = NULL;
        if (size > 0) {
            buf = kmalloc(size, GFP_KERNEL);
            if (!buf) return;
            uint32_t got = 0;
            if (disk_read_file(child, buf, size, &got) != 0) { kfree(buf); return; }
            size = got;
        }
        struct dentry *d = create_dentry(c->parent->d_sb, c->parent, name, ino, S_IFREG | 0644);
        if (!d || !d->d_inode || d->d_inode->i_ino != ino) {
            g_next_dyn_ino--;
            if (d) dput(d);
            if (buf) kfree(buf);
            return;
        }
        d->d_inode->i_data = buf;
        d->d_inode->i_data_cap = size;
        d->d_inode->i_data_own = VFS_DATA_OWNED;   /* 投影缓冲由本 inode 自持 */
        d->d_inode->i_size = size;
        c->rec->created[c->rec->created_n++] = d;
        c->total += size;
    }
}

/* 挂载: 把磁盘目录 dpath 投影到 VFS 路径 vpath(只读; 挂载点不存在则创建)。
   返回: 0 成功 / -1 磁盘未挂载 / -2 参数错 / -3 挂载表满 / -4 该点已挂载 / -5 挂载点无效 */
int sys_mount_fat(const char *dpath, const char *vpath) {
    if (!dpath || !*dpath || !vpath || !*vpath) return -2;
    if (!disk_is_mounted()) return -1;
    int slot = -1;
    for (int i = 0; i < VFS_MOUNT_MAX; i++) {
        if (g_vmounts[i].used) {
            if (strcmp(g_vmounts[i].vpath, vpath) == 0) return -4;
        } else if (slot < 0) {
            slot = i;
        }
    }
    if (slot < 0) return -3;
    int mr = sys_mkdir(vpath);
    if (mr != 0 && mr != -2) return -5;
    struct dentry *pt = lookup_path(root_dentry, vpath);
    if (!pt || !pt->d_inode || !S_ISDIR(pt->d_inode->i_mode)) {
        if (pt) dput(pt);
        return -5;
    }
    struct vfs_mount_rec *rec = &g_vmounts[slot];
    rec->created_n = 0;
    snprintf(rec->vpath, sizeof(rec->vpath), "%s", vpath);
    snprintf(rec->dpath, sizeof(rec->dpath), "%s", dpath);
    rec->point = pt;
    struct vfs_proj c;
    c.rec = rec;
    c.parent = pt;
    snprintf(c.base, sizeof(c.base), "%s", dpath);
    c.depth = 0;
    c.total = 0;
    int dr = disk_listdir(dpath, vfs_proj_cb, &c);
    if (dr != 0) {
        /* 原实现无视返回值，直接 rec->used=1 并返回 0：磁盘上目录不存在
           （或目录项超 512 读不出）时一个投影条目都没建，用户却看到「挂载成功」，
           目录空着且槽位被占（再挂返回 -4），数据「消失」且无任何错误提示。
           失败必须回滚：投影 dentry 逆序归还（先子后父，父链须存活），
           再归还挂载点引用，不留任何残留。 */
        for (int k = rec->created_n - 1; k >= 0; k--) {
            dput(rec->created[k]);
            rec->created[k] = NULL;
        }
        rec->created_n = 0;
        rec->point = NULL;
        rec->vpath[0] = '\0';
        rec->dpath[0] = '\0';
        dput(pt);                              /* 归还 lookup_path 的 +1 */
        return -5;                             /* 挂载点无效/磁盘路径不可投影 */
    }
    rec->used = 1;
    return 0;
}

/* 卸载: 逆序释放本挂载创建的全部投影 dentry(dput 归零自动摘链/释放)。 */
int sys_umount_fat(const char *vpath) {
    if (!vpath || !*vpath) return -2;
    for (int i = 0; i < VFS_MOUNT_MAX; i++) {
        if (!g_vmounts[i].used || strcmp(g_vmounts[i].vpath, vpath) != 0) continue;
        struct vfs_mount_rec *rec = &g_vmounts[i];
        for (int k = rec->created_n - 1; k >= 0; k--) {
            dput(rec->created[k]);            /* 先子后父, 父的子链表须存活 */
            rec->created[k] = NULL;
        }
        if (rec->point) dput(rec->point);
        rec->point = NULL;
        rec->created_n = 0;
        rec->used = 0;
        rec->vpath[0] = '\0';
        rec->dpath[0] = '\0';
        return 0;
    }
    return -1;                                /* 该点未挂载 */
}

/* 枚举挂载(供"挂载"命令无参列出)。返回 1=有效 / 0=无更多。 */
int sys_mount_enum(int index, char *vpath_out, int vcap, char *dpath_out, int dcap) {
    if (index < 0 || index >= VFS_MOUNT_MAX || !g_vmounts[index].used) return 0;
    if (vpath_out && vcap > 0) snprintf(vpath_out, (size_t)vcap, "%s", g_vmounts[index].vpath);
    if (dpath_out && dcap > 0) snprintf(dpath_out, (size_t)dcap, "%s", g_vmounts[index].dpath);
    return 1;
}

/* ============================================================================
 * 账户与标准路径 —— 内核零知识
 * ----------------------------------------------------------------------------
 * 内核不含任何配置文件路径或目录名；家目录/常用路径由用户态解析 rootfs 后
 * 经 sys_set_home_dir / sys_set_path_dir 写入，sys_get_* 只回读（初值 "/" 与空串）。
 * ABI: 导出表只增不减，旧二进制引用的 sys_get_* 仍然可用。
 * ========================================================================== */
#define KERNEL_PATH_MAX 128
static char g_kernel_home[KERNEL_PATH_MAX] = "/";
/* 索引与 sys_get_path_dir 的 which 一致: 1..4 为绝对路径, 6..8 为家目录下子目录名 */
static char g_kernel_paths[9][KERNEL_PATH_MAX];

static void kpath_copy(char *dst, const char *src) {
    int i = 0;
    if (!dst) return;
    if (src) {
        while (src[i] && i < KERNEL_PATH_MAX - 1) { dst[i] = src[i]; i++; }
    }
    dst[i] = '\0';
}

/* 由用户态(会话/终端)在解析完 rootfs 配置后调用。 */
int sys_set_home_dir(const char *path) {
    if (!path || !*path) return -1;
    kpath_copy(g_kernel_home, path);
    return 0;
}

/* which: 1=系统 2=命令 3=软件 4=账户根(绝对路径)
          6=桌面 7=文档 8=下载(家目录下的子目录名) */
int sys_set_path_dir(int which, const char *path) {
    if (which < 0 || which >= (int)(sizeof(g_kernel_paths) / sizeof(g_kernel_paths[0])))
        return -1;
    kpath_copy(g_kernel_paths[which], path ? path : "");
    return 0;
}

const char *sys_get_home_dir(void) {
    return g_kernel_home;
}

/* 通用标准路径 getter。返回内核静态缓冲区, 调用方须立即复制。 */
const char *sys_get_path_dir(int which) {
    static char joined[KERNEL_PATH_MAX * 2];
    if (which == 0) return "/";
    if (which == 5) return g_kernel_home;
    if (which < 0 || which >= (int)(sizeof(g_kernel_paths) / sizeof(g_kernel_paths[0])))
        return "";
    if (which >= 6 && which <= 8) {
        if (!g_kernel_paths[which][0]) return "";
        snprintf(joined, sizeof(joined), "%s/%s", g_kernel_home, g_kernel_paths[which]);
        return joined;
    }
    return g_kernel_paths[which];
}

/* 递归释放整棵子树（含 d 自己），消耗调用方持有的那一次引用；调用方不要再 dput。
   无 list_for_each_entry_safe，手写 next 保存遍历。 */
/* ============================================================================
 * dentry 子树释放
 * ----------------------------------------------------------------------------
 * 引用契约：free_dentry_tree(d) 先释放后代、再释放 d 自己，【消耗调用方持有的 * 那一次引用】——调用方不要再 dput。重复减引用会把 d_count 减到已回收内存,
 * 触发 dput 下溢并破坏整棵树。
 * 子项仍被 open 持有时不按树上那一份释放: 摘链+断父指针, 只减引用,
 * 由最后的持有者在 close(dput) 时回收。
 * ==========================================================================*/
/* 前向声明 */
static void dentry_detach_and_free(struct dentry *d);

static void dentry_release_children(struct dentry *d) {
    /* 遍历子链并逐个摘除：与并发 create/lookup 必须互斥，否则
       pos->next 指向的节点可能已被对方摘走（读到已释放内存）。 */
    vfs_meta_enter();
    struct list_head *pos = d->d_subdirs.next;
    while (pos != &d->d_subdirs) {
        struct list_head *next = pos->next;   /* 先保存（子节点释放后仍有效） */
        struct dentry *child = list_entry(pos, struct dentry, d_child);
        /* 子项还有别的持有者(如已 open 的 fd)时不能按树上那份引用释放，也不能
           留在即将 kfree 的父链表里(否则 d_parent 悬垂)。摘链+断父指针，只减引用。 */
        if (atomic_load(&child->d_count) > 1) {
            dentry_release_children(child);       /* 子树照旧先递归释放 */
            list_del(&child->d_child);
            INIT_LIST_HEAD(&child->d_child);
            child->d_parent = NULL;
            dput(child);                          /* ≠0: 只减引用, 不释放 */
            pos = next;
            continue;
        }
        /* 先递归子树，再释放后代（消耗树上那一次引用） */
        dentry_release_children(child);
        dentry_detach_and_free(child);
        pos = next;
    }
    vfs_meta_leave();
}

/* 摘掉 d 的挂接并释放（消耗调用方持有的那一次引用） */
static void dentry_detach_and_free(struct dentry *d) {
    if (!d) return;
    /* 走 dput 的标准流程：引用不为 1 时不释放，其它持有者的引用仍被尊重。 */
    dput(d);
}

/* 兼容入口：释放整棵子树（含 d 自己），消耗调用方持有的那一次引用。
   调用方【不要】在之后再次 dput(d)。

   删除必须消耗【两份】引用，原实现只消耗一份：
     · create_dentry 里 atomic_init(&d_count, 1) —— 这是"挂在父目录树上"的那一份；
     · lookup_path / d_lookup 返回时 +1 —— 调用方持有的那一份。
   只 dput 一次（归还调用方）后 d_count 恒 >= 1，dput 的 old==1 释放分支
   永远不触发：目录项既不摘链也不释放。实测症状（.8）：sys_unlink 返回 0，
   紧接着 open 同一路径却仍拿到 fd。sys_rmdir / sys_rename 覆盖目标同样受影响。

   若还有 fd 持有引用，也要先把路径从父链摘掉（Linux 语义：unlink 之后路径
   立即消失，对象由最后一个持有者在 close 时回收）。d_parent 置空后，
   d_lookup 的 "d_parent == parent" 判据也不会再命中这个残留项。 */
static void free_dentry_tree(struct dentry *d) {
    if (!d) return;
    dentry_release_children(d);

    vfs_meta_enter();
    if (d->d_parent && d != root_dentry) {
        list_del(&d->d_child);
        INIT_LIST_HEAD(&d->d_child);
        d->d_parent = NULL;
    }
    vfs_meta_leave();

    /* 第一次还"树上那份"（refs>=2 时绝不会归零，不会提前 kfree）；
       第二次还调用方 lookup 的 +1 —— 无其它持有者时在这里归零并释放。 */
    if (atomic_load(&d->d_count) >= 2) dput(d);
    dput(d);
}

/* 删除目录并递归删除其下所有内容（软件包卸载）。
   返回: 0 成功 / -1 失败（路径不存在/不是目录/根目录） */
int sys_rmdir(const char *path) {
    if (!path || !*path) return -1;
    if (path_last_is_dot(path)) return -1;      /* "."/".." 不是可删除的目录项 */
    /* 删除目录项本身：末段是符号链接时不能跟随(否则删的是链接目标) */
    struct dentry *d = lookup_path_ex(root_dentry, path, 0);
    if (!d) return -1;
    if (!d->d_inode || !S_ISDIR(d->d_inode->i_mode)) { dput(d); return -1; }
    if (d == root_dentry || d->d_parent == NULL || d->d_parent == d) {
        dput(d); return -1;   /* 保护根目录 */
    }
    /* free_dentry_tree 已消耗 lookup_path 的 +1，这里不能再 dput ——
       否则会减到已释放内存（dput 计数下溢）。 */
    free_dentry_tree(d);
    return 0;
}

/* 删除文件（rm/mv 依赖）。
   返回: 0 成功 / -1 失败（路径不存在/是目录/根目录） */
int sys_unlink(const char *path) {
    if (!path || !*path) return -1;
    if (path_last_is_dot(path)) return -1;      /* "."/".." 不是可删除的目录项 */
    /* rm 一个符号链接应当删链接本身，而不是链接指向的文件 */
    struct dentry *d = lookup_path_ex(root_dentry, path, 0);
    if (!d) return -1;
    if (!d->d_inode || S_ISDIR(d->d_inode->i_mode)) { dput(d); return -1; }
    if (d == root_dentry || d->d_parent == NULL || d->d_parent == d) {
        dput(d); return -1;
    }
    /* 无子节点，free_dentry_tree 即"摘除+释放"，已消耗 lookup_path 的 +1。 */
    free_dentry_tree(d);
    return 0;
}

/* ============================================================================
 * sys_rename — 重命名 / 移动
 * ----------------------------------------------------------------------------
 * 复用既有 VFS 原语：建新目录项并复制 i_size/i_data/i_link（内容随 inode 走），
 * 再摘旧目录项。支持覆盖目标与跨目录移动；失败返回负 errno，成功 0。
 * 目录移进自己的子树(mv a a/b)返回 -22(EINVAL)，否则整棵子树会脱落并永久泄漏。
 * ==========================================================================*/
int sys_rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !*oldpath || !newpath || !*newpath) return -22;   /* EINVAL */
    if (path_last_is_dot(oldpath) || path_last_is_dot(newpath)) return -22;

    /* 重命名/移动作用于目录项本身，末段是符号链接时不跟随 */
    struct dentry *old = lookup_path_ex(root_dentry, oldpath, 0);
    if (!old || !old->d_inode) { if (old) dput(old); return -2; }     /* ENOENT */
    if (old == root_dentry) { dput(old); return -16; }                /* EBUSY：不搬根 */

    char *copy = strdup(newpath);
    if (!copy) { dput(old); return -12; }                             /* ENOMEM */
    size_t n = strlen(copy);
    while (n > 1 && copy[n - 1] == '/') copy[--n] = '\0';
    char *slash = strrchr(copy, '/');
    char *name = slash ? slash + 1 : copy;
    if (!name[0]) { kfree(copy); dput(old); return -22; }

    struct dentry *nparent;
    if (slash) {
        if (slash == copy) nparent = dget(root_dentry);
        else { *slash = '\0'; nparent = lookup_path(root_dentry, copy); }
    } else {
        nparent = dget(root_dentry);
    }
    if (!nparent) { kfree(copy); dput(old); return -2; }

    /* 目标不能落在源自己的子树里（如 mv a a/b）：沿新父目录上溯，命中 old 即拒绝。 */
    for (struct dentry *p = nparent; p; p = p->d_parent) {
        if (p == old) {
            dput(nparent);
            kfree(copy);
            dput(old);
            return -22;                                              /* EINVAL */
        }
    }

    /* 目标已存在则先摘除（简化：不做"目录只能覆盖空目录"的严格校验）。 */
    struct qstr nq = { name, (uint32_t)strlen(name), hash_string(name) };
    struct dentry *exist = d_lookup(nparent, &nq);
    if (exist) {
        if (exist == old) {                 /* 源与目标相同：空操作 */
            dput(exist);
            dput(nparent);
            kfree(copy); dput(old);
            return 0;
        }
        /* free_dentry_tree 已消耗 d_lookup 的 +1，不要再 dput(exist)。 */
        free_dentry_tree(exist);
    }

    /* P0-17: 目录的改名/移动 = 搬移 dentry 本身（改名 + 换父目录），inode 与整棵
       子树原样保留。原实现给目录新建 inode 后 free_dentry_tree(old)，会把全部子目录/
       文件连同数据一起释放，而新目录却是空的 —— 内容永久丢失。子项的 d_parent 仍指向
       old（old 不释放），故子树完整；已 open 的 fd 也因 inode 不变而继续有效。
       普通文件无子树，仍走下方"新建 inode + 拷贝数据"路径。 */
    if (S_ISDIR(old->d_inode->i_mode)) {
        char *nn = strdup(name);
        if (!nn) {
            dput(nparent);
            kfree(copy); dput(old);
            return -12;                                          /* ENOMEM */
        }
        /* 先摘旧挂接、再改身份、最后挂到新父目录，避免中途被 d_lookup 命中半新半旧态。
           这五步（摘两条链 → 改名 → 挂两条链）必须整体互斥，否则并发 d_lookup
           会拿旧 hash 找到新名字的项，或在两次 list_add 之间看到"半挂在两个父目录"。 */
        vfs_meta_enter();
        list_del(&old->d_child);
        INIT_LIST_HEAD(&old->d_child);
        list_del(&old->d_hash);
        INIT_LIST_HEAD(&old->d_hash);
        kfree((void *)old->d_name.name);
        old->d_name.name = nn;
        old->d_name.len  = (uint32_t)strlen(nn);
        old->d_name.hash = hash_string(nn);
        old->d_parent    = nparent;
        list_add_tail(&old->d_child, &nparent->d_subdirs);
        ino_t npino = nparent->d_inode ? nparent->d_inode->i_ino : 0;
        list_add(&old->d_hash, &dentry_hashtable[hash_dentry(npino, nn)]);
        vfs_meta_leave();
        old->d_inode->i_ctime = current_time();
        dput(old);                          /* 归还 lookup 的 +1；树上那份保留，子树不动 */
        dput(nparent);
        kfree(copy);
        return 0;
    }

    ino_t ino = g_next_dyn_ino++;
    struct dentry *nd = create_dentry(nparent->d_sb, nparent, name, ino,
                                      old->d_inode->i_mode);
    if (!nd) {
        g_next_dyn_ino--;
        dput(nparent);
        kfree(copy); dput(old);
        return -12;
    }
    if (nd->d_inode && nd->d_inode->i_ino != ino) {
        /* create_dentry 发现同名已存在（理论上前面已摘除，这里兜底） */
        g_next_dyn_ino--;
        dput(nparent);
        kfree(copy); dput(old);
        return -17;                                                  /* EEXIST */
    }
    /* 新 inode 自有一份数据副本: 旧 inode 释放时带走自己那份, 不留悬垂指针。 */
    if (nd->d_inode && old->d_inode) {
        uint64_t sz  = old->d_inode->i_size;
        if (sz > 0 && old->d_inode->i_data) {
            void *nb = kmalloc((size_t)sz, GFP_KERNEL);
            if (!nb) {
                g_next_dyn_ino--;
                dput(nparent);
                kfree(copy); dput(old);
                return -12;                                          /* ENOMEM */
            }
            memcpy(nb, old->d_inode->i_data, (size_t)sz);
            nd->d_inode->i_data = nb;
            nd->d_inode->i_data_cap = (size_t)sz;
            nd->d_inode->i_data_own = VFS_DATA_OWNED;   /* 副本自有, 与源 inode 无关 */
        }
        nd->d_inode->i_size = sz;
        nd->d_inode->i_fop = old->d_inode->i_fop;
        if (S_ISLNK(old->d_inode->i_mode) && old->d_inode->i_link) {
            size_t ll = strlen(old->d_inode->i_link) + 1;
            char *lb = kmalloc(ll, GFP_KERNEL);
            if (!lb) {
                kfree(nd->d_inode->i_data);
                nd->d_inode->i_data = NULL;
                nd->d_inode->i_data_cap = 0;
                g_next_dyn_ino--;
                dput(nparent);
                kfree(copy); dput(old);
                return -12;
            }
            memcpy(lb, old->d_inode->i_link, ll);
            nd->d_inode->i_link = lb;
            nd->d_inode->i_link_cap = (uint32_t)ll;
        }
    }

    /* 摘除旧目录项（free_dentry_tree 已消耗它的引用，不要再 dput(old)） */
    free_dentry_tree(old);
    dput(nparent);
    kfree(copy);
    return 0;
}

/* 修改权限位，保留类型位。
   返回: 0 成功 / -1 失败（路径不存在） */
int sys_chmod(const char *path, unsigned int mode) {
    if (!path || !*path) return -1;
    struct dentry *d = lookup_path(root_dentry, path);
    if (!d || !d->d_inode) { if (d) dput(d); return -1; }
    d->d_inode->i_mode = (umode_t)((d->d_inode->i_mode & S_IFMT) | (mode & 07777));
    dput(d);
    return 0;
}

/* 读取符号链接目标（不跟随）。返回 0 成功 / -1 非链接或不存在。
   不能用 lookup_path（它会跟随）；先查父目录，再对末段 d_lookup。 */
int sys_readlink(const char *path, char *buf, int cap) {
    if (!path || !*path || !buf || cap <= 0) return -1;
    char *copy = strdup(path);
    if (!copy) return -1;
    size_t n = strlen(copy);
    while (n > 1 && copy[n - 1] == '/') copy[--n] = '\0';
    char *slash = strrchr(copy, '/');
    char *name = slash ? slash + 1 : copy;
    if (!name[0]) { kfree(copy); return -1; }
    struct dentry *parent;
    if (slash) {
        if (slash == copy) parent = dget(root_dentry);         /* "/xxx" → 根下 */
        else { *slash = '\0'; parent = lookup_path(root_dentry, copy); }
    } else {
        parent = dget(root_dentry);
    }
    if (!parent) { kfree(copy); return -1; }
    struct qstr qname = { .name = name, .len = (uint32_t)strlen(name),
                          .hash = hash_string(name) };
    struct dentry *d = d_lookup(parent, &qname);     /* 不跟随链接 */
    dput(parent);                                     /* 归还 lookup 的引用 */
    if (!d) { kfree(copy); return -1; }
    int rc = -1;
    if (d->d_inode && S_ISLNK(d->d_inode->i_mode)) {
        const char *tgt = d->d_inode->i_link;
        if (tgt) {
            int i = 0;
            while (tgt[i] && i < cap - 1) { buf[i] = tgt[i]; i++; }
            buf[i] = '\0';
            rc = 0;
        }
    }
    dput(d);
    kfree(copy);
    return rc;
}

/* 创建符号链接：inode 类型 S_IFLNK，目标路径存 i_link（独立于文件内容）。
   lookup_path 解析到该 dentry 时自动跟随。返回 0 成功 / -1 失败 */
int sys_symlink(const char *target, const char *linkpath) {
    if (!target || !*target || !linkpath || !*linkpath) return -1;
    int r = sys_create_file(linkpath);
    if (r < 0 && r != -2) return -1;
    /* 不跟随末段：linkpath 已是符号链接时改写它自己，而不是顺着它改目标文件。 */
    struct dentry *d = lookup_path_ex(root_dentry, linkpath, 0);
    if (!d || !d->d_inode) { if (d) dput(d); return -1; }
    struct inode *in = d->d_inode;
    /* 先校验既有对象类型。sys_create_file 对已存在的路径返回 -2 后代码直接
       沿用该 inode；若那是目录，下面把 i_mode 改成 S_IFLNK 会让它的子项仍挂在
       d_subdirs 里、d_parent 仍指向它，但类型已是链接 —— 整棵子树既列不出也删不掉
       （sys_rmdir 因 !S_ISDIR 拒绝），成为永久泄漏。非普通文件/非链接一律拒绝。 */
    if (!S_ISREG(in->i_mode) && !S_ISLNK(in->i_mode)) { dput(d); return -1; }
    size_t tlen = strlen(target);
    if (!in->i_link || in->i_link_cap < tlen + 1) {
        char *nb = kmalloc(tlen + 1, 0);
        if (!nb) { dput(d); return -1; }
        kfree(in->i_link);
        in->i_link = nb;
        in->i_link_cap = (uint32_t)(tlen + 1);
    }
    for (size_t i = 0; i < tlen; i++) in->i_link[i] = target[i];
    in->i_link[tlen] = '\0';
    in->i_size = (loff_t)tlen;
    in->i_mode = (umode_t)(S_IFLNK | 0777);
    /* 普通文件被就地改造成链接后，i_data 仍被本 inode 持有但已再无可达
       路径（读内容走 i_link），不归还会在每次 symlink 覆盖时泄漏一块。放在
       i_link 分配成功之后归还，避免分配失败时把原内容白丢。 */
    if (in->i_data) {
        if (in->i_data_own == VFS_DATA_OWNED) kfree(in->i_data);
        else if (in->i_data_own == VFS_DATA_SHARED && in->i_borrow)
            vfs_data_release(in->i_borrow);
        in->i_data = NULL;
        in->i_data_cap = 0;
        in->i_data_own = VFS_DATA_OWNED;
        in->i_borrow = NULL;
    }
    dput(d);
    return 0;
}

// ==================== 文件操作 ====================

static int aura_open(struct inode *inode, struct file *file) {
    file->f_inode = inode;
    file->f_pos = 0;
    /* P1-19: 不再使用"open 加锁、close 才解锁"的文件锁。原实现把锁持有到 fd 结束，
       另一任务 open 同一文件即在忙等锁里死锁；且该锁是 sched_yield 自旋锁，在终端
        init 的"同步宿主执行流"(tick 不切走)里一旦 contention 就永久自旋，开机卡死。
       fd 生命周期改由引用计数钉住：sys_open 对 i_count/d_count +1，sys_close 归还，
       inode 在 fd 存续期间不会被 unlink/rename 释放。open 只初始化 per-fd 字段。 */
    return 0;
}

static int aura_release(struct inode *inode, struct file *file) {
    /* 无锁可解；引用计数由 sys_close 归还（iput/dput）。 */
    (void)inode;
    (void)file;
    return 0;
}

/* 内存 FS 数据面：文件内容存 inode->i_data（懒分配，按 2 倍扩容），i_size 为已写长度。 */
static ssize_t aura_read(struct file *file, char *buf, size_t count, loff_t *pos) {
    if (!file || !file->f_inode || !buf) return -1;
    struct inode *inode = file->f_inode;
    if (!inode->i_data) return 0;                    /* 空文件 */
    loff_t size = inode->i_size;
    /* 防御: i_size 是逻辑长度, 实际可读字节数不能超过已分配容量 */
    if (size > (loff_t)inode->i_data_cap) size = (loff_t)inode->i_data_cap;
    loff_t off = *pos;
    if (off < 0 || off >= size) return 0;
    size_t n = count;
    if ((loff_t)n > size - off) n = (size_t)(size - off);
    memcpy(buf, (const char *)inode->i_data + off, n);
    *pos = off + (loff_t)n;
    return (ssize_t)n;
}

static ssize_t aura_write(struct file *file, const char *buf, size_t count, loff_t *pos) {
    if (!file || !file->f_inode || !buf) return -1;
    struct inode *inode = file->f_inode;
    loff_t off = *pos;
    if (off < 0 || count == 0) return count ? -1 : 0;
    loff_t need = off + (loff_t)count;
    /* off 来自 lseek（用户态可给任意值）：显式拒绝溢出与超上限，
       否则 need 回绕成负数，按 size_t 用会写坏堆。 */
    if (need < off) return -1;
    if (need > (loff_t)AURA_FILE_MAX) return -1;

    /* 非自有数据(借用/共享)不可原地改写: 先复制成私有缓冲, 再转为 OWNED。 */
    if (inode->i_data_own != VFS_DATA_OWNED) {
        size_t cap = 4096u;
        while (cap < (size_t)need) {
            if (cap > AURA_FILE_MAX / 2) { cap = AURA_FILE_MAX; break; }
            cap *= 2;
        }
        if (cap < (size_t)inode->i_size) cap = (size_t)inode->i_size;
        void *nb = kmalloc(cap, GFP_KERNEL);
        if (!nb) return -1;
        size_t keep = (inode->i_size > 0) ? (size_t)inode->i_size : 0;
        if (keep > cap) keep = cap;
        if (keep && inode->i_data) memcpy(nb, inode->i_data, keep);
        if (inode->i_data_own == VFS_DATA_SHARED && inode->i_borrow)
            vfs_data_release(inode->i_borrow);
        inode->i_borrow = NULL;
        inode->i_data_own = VFS_DATA_OWNED;
        inode->i_data = nb;
        inode->i_data_cap = cap;
    }

    if (!inode->i_data || (size_t)need > inode->i_data_cap) {
        /* 懒分配，按 2 倍扩容：避免每次扩容都全量搬移（O(n²)）。 */
        size_t cap = inode->i_data_cap ? inode->i_data_cap : 4096u;
        while (cap < (size_t)need) {
            if (cap > AURA_FILE_MAX / 2) { cap = AURA_FILE_MAX; break; }
            cap *= 2;
        }
        void *nb = kmalloc(cap, GFP_KERNEL);
        if (!nb) return -1;
        /* 不变式: 没有数据缓冲 ⇒ 文件长度必须是 0（否则头 keep 字节无从拷贝） */
        if (!inode->i_data) inode->i_size = 0;
        size_t keep = (inode->i_size > 0) ? (size_t)inode->i_size : 0;
        if (keep > cap) keep = cap;
        if (keep && inode->i_data) memcpy(nb, inode->i_data, keep);
        kfree(inode->i_data);
        inode->i_data = nb;
        inode->i_data_cap = cap;
    }
    /* 稀疏空洞（seek 越过 EOF 再写）必须清零，否则会泄露堆中旧内容。 */
    if (off > inode->i_size)
        memset((char *)inode->i_data + inode->i_size, 0, (size_t)(off - inode->i_size));

    memcpy((char *)inode->i_data + off, buf, count);
    if (need > inode->i_size) inode->i_size = need;
    *pos = need;
    return (ssize_t)count;
}

static const struct file_operations aura_file_fops = {
    .open       = aura_open,
    .release    = aura_release,
    .read       = aura_read,
    .write      = aura_write,
};

// ==================== 目录操作 ====================

struct dir_context {
    loff_t pos;
};

static int aura_iterate(struct file *file, struct dir_context *ctx) {
    /* 防御：dentry 可能为空 */
    if (!file || !file->f_path.dentry) return -1;
    (void)ctx;
    /* 目录列举实际走 sys_listdir；DIR 的 file_operations 没有逐项回调，
       此处不能返回 0 假报"遍历完成"。 */
    return -38;                                 /* ENOSYS */
}

static const struct file_operations aura_dir_fops = {
    .open       = aura_open,
    .release    = aura_release,
    .iterate    = aura_iterate,
};

// ==================== 初始化 ====================

void aura_filesystem_init(void) {
    int i;
    
    // 初始化哈希表
    for (i = 0; i < INODE_HASH_SIZE; i++) {
        INIT_LIST_HEAD(&inode_hashtable[i]);
    }
    for (i = 0; i < DENTRY_HASH_SIZE; i++) {
        INIT_LIST_HEAD(&dentry_hashtable[i]);
    }
    
    // 注册文件系统
    aura_fs_type.next = NULL;
    
    // 挂载根文件系统
    root_dentry = aura_mount(&aura_fs_type, 0, NULL, NULL);
}

/* 串口版目录树：经 COM1 输出，不受 fbcon 滚动影响，QEMU -serial stdio 可完整捕获。 */
extern int dbg_putchar(int c);
static void serial_print(const char *s) {
    while (s && *s) {
        if (*s == '\n') dbg_putchar('\r');
        dbg_putchar(*s);
        s++;
    }
}

void aura_print_directory_tree_serial(struct dentry *dentry, int depth) {
    struct dentry *child;
    char line[512];
    int i, len = 0;
    
    for (i = 0; i < depth && len < 200; i++) {
        line[len++] = ' ';
        line[len++] = ' ';
    }
    len += snprintf(line + len, sizeof(line) - len, "|-- %s\n",
                    dentry->d_name.name);
    serial_print(line);
    
    list_for_each_entry(child, &dentry->d_subdirs, d_child) {
        aura_print_directory_tree_serial(child, depth + 1);
    }
}

void aura_print_whole_tree_serial(void) {
    serial_print("\n==== AuraOS 文件系统目录结构 ====\n");
    if (root_dentry)
        aura_print_directory_tree_serial(root_dentry, 0);
    else
        serial_print("(根目录未初始化)\n");
    serial_print("==================================\n");
}

// ============================================================================
// VFS初始化 - 供内核入口调用
// ============================================================================

int vfs_init(void) {
    aura_filesystem_init();

    printk("VFS: 虚拟文件系统初始化完成\n");
    printk("VFS: 根文件系统已挂载\n");

    /* vfs_init 只管文件系统（挂载根/建基础目录）。
       ISO 预置应用包注册已移到 内核入口.c，避免应用卡顿表现为"内核启动卡死"。 */

    (void)文件系统模块注册总线();
    return 0;
}

/* ============================================================================
 * 通用「按路径注册」—— VFS 目录树唯一落盘入口
 * ----------------------------------------------------------------------------
 * 引导器 cmdline 即 VFS 内相对路径，逐级建目录再挂文件，不剥前缀、不取 basename。
 * 内核不认识目录名/账户名，全部来自构建期数据。
 * ========================================================================== */

/* 逐级建目录，返回末级父目录（借用引用，树自己持有；不要 dput）。
   leaf 输出最后一段（文件名/目录名），超长返回 NULL。 */
static struct dentry *vfs_ensure_parent(const char *relpath, char *leaf, int leaf_cap) {
    char buf[224];
    char *seg;
    struct dentry *parent = root_dentry;
    int n;

    if (!relpath || !*relpath || !leaf || leaf_cap <= 0) return NULL;
    while (*relpath == '/') relpath++;
    n = (int)strlen(relpath);
    if (n <= 0 || n >= (int)sizeof(buf)) return NULL;
    memcpy(buf, relpath, (size_t)n);
    buf[n] = '\0';

    seg = buf;
    for (;;) {
        char *sl = strchr(seg, '/');
        struct qstr d_q;
        struct dentry *d;
        int existed;
        if (!sl) break;
        *sl = '\0';
        if (!seg[0]) return NULL;                  /* "a//b" 这类空段: 拒绝 */
        d_q.name = seg;
        d_q.len = (uint32_t)strlen(seg);
        d_q.hash = hash_string(seg);
        d = d_lookup(parent, &d_q);
        existed = (d != NULL);
        if (!d) d = create_dentry(root_sb, parent, seg, g_next_dyn_ino++, S_IFDIR | 0755);
        if (!d) return NULL;
        if (existed) dput(d);                      /* 归还 d_lookup 的 +1, 树那份仍在 */
        parent = d;
        seg = sl + 1;
    }
    if (!seg[0]) return NULL;
    snprintf(leaf, (size_t)leaf_cap, "%s", seg);
    return parent;
}

/* 在 relpath 处建立条目。data_own 由调用方声明：OWNED 复制到内核堆；
   SHARED 借用外部只读缓冲并持引用；BORROWED 借用但不持引用。
   复制/取引用失败如实失败，不回退到模块源指针。 */
static int vfs_register_entry(const char *relpath, const void *data, uint32_t len,
                              int is_dir, int data_own) {
    char leaf[192];
    struct dentry *parent = vfs_ensure_parent(relpath, leaf, sizeof(leaf));
    struct dentry *d;
    int existed = 0;

    if (!parent) return 0;
    {
        struct qstr q = { leaf, (uint32_t)strlen(leaf), hash_string(leaf) };
        d = d_lookup(parent, &q);
        existed = (d != NULL);
    }
    if (!d) {
        d = create_dentry(root_sb, parent, leaf, g_next_dyn_ino++,
                          is_dir ? (S_IFDIR | 0755) : (S_IFREG | 0644));
    }
    if (!d || !d->d_inode) { if (d) dput(d); return 0; }

    if (!is_dir) {
        struct inode *in = d->d_inode;
        void *dst = (void *)(uintptr_t)data;
        struct vfs_borrow *tok = NULL;
        if (data_own == VFS_DATA_OWNED && data && len > 0) {
            void *cp = kmalloc((size_t)len, GFP_KERNEL);
            if (!cp) {
                /* 分配失败如实失败, 不把 i_data 指向可能被复用的模块源。 */
                printk("[K65] 注册失败: 复制缓冲分配失败(%u 字节): %s\n",
                       (unsigned)len, relpath);
                if (existed) dput(d);
                return 0;
            }
            memcpy(cp, data, (size_t)len);
            dst = cp;
        } else if (data_own == VFS_DATA_SHARED && data && len > 0) {
            tok = vfs_data_acquire(data, len);
            if (!tok) {
                printk("[K65] 注册失败: 借用引用登记失败(%u 字节): %s\n",
                       (unsigned)len, relpath);
                if (existed) dput(d);
                return 0;
            }
        }
        /* 覆盖已有条目时先按旧状态归还旧数据。 */
        if (existed && in->i_data) {
            if (in->i_data_own == VFS_DATA_OWNED) kfree(in->i_data);
            else if (in->i_data_own == VFS_DATA_SHARED && in->i_borrow)
                vfs_data_release(in->i_borrow);
        }
        in->i_data = dst;
        in->i_data_cap = len;
        in->i_size = len;
        in->i_data_own = (uint8_t)data_own;
        in->i_borrow = tok;
        in->i_fop = &aura_file_fops;
    }
    if (existed) {
        dput(d);      /* 归还 d_lookup 的 +1 */
    }
    return 1;
}

/* 精确路径查找失败时, 按 ISO 登记表重建条目(自愈)。
   返回 0 = 条目已存在或已重建; -1 = 不在 ISO 登记表。 */
static int vfs_iso_revive(const char *path) {
    if (!path || !*path) return -1;
    const char *p = path;
    while (*p == '/') p++;
    for (int i = 0; i < g_iso_count; i++) {
        if (strcmp(g_iso_files[i].path, p) != 0) continue;
        if (!g_iso_files[i].data || g_iso_files[i].len == 0) return 0;
        return vfs_register_entry(g_iso_files[i].path, g_iso_files[i].data,
                                  g_iso_files[i].len, 0, VFS_DATA_SHARED) ? 0 : -1;
    }
    return -1;
}

/* 按 ISO 登记表直接取出/创建文件条目并返回 dentry(调用方持一份引用)。
   用于精确路径查找失败时仍能把文件交给 open —— 不依赖已损坏的哈希链。 */
static struct dentry *vfs_iso_materialize(const char *path) {
    if (!path || !*path || !root_dentry) return NULL;
    const char *p = path;
    while (*p == '/') p++;
    const struct vfs_iso_file *e = NULL;
    for (int i = 0; i < g_iso_count; i++)
        if (strcmp(g_iso_files[i].path, p) == 0) { e = &g_iso_files[i]; break; }
    if (!e || !e->data || e->len == 0) return NULL;

    char leaf[192];
    struct dentry *parent = root_dentry;
    snprintf(leaf, sizeof(leaf), "%s", e->path);   /* 平铺: 不依赖已损坏的父链 */
    struct qstr q = { leaf, (uint32_t)strlen(leaf), hash_string(leaf) };
    struct dentry *d = d_lookup(parent, &q);
    int created = 0;
    if (!d) {
        d = create_dentry(root_sb, parent, leaf, g_next_dyn_ino++, S_IFREG | 0644);
        created = 1;
    }
    if (!d || !d->d_inode) { if (d) dput(d); return NULL; }
    struct inode *in = d->d_inode;
    if (in->i_data && in->i_data_own == VFS_DATA_OWNED) kfree(in->i_data);
    else if (in->i_data_own == VFS_DATA_SHARED && in->i_borrow)
        vfs_data_release(in->i_borrow);
    {
        void *tok = vfs_data_acquire(e->data, e->len);
        in->i_data = (void *)e->data;
        in->i_data_cap = e->len;
        in->i_size = e->len;
        in->i_data_own = VFS_DATA_SHARED;
        in->i_borrow = (struct vfs_borrow *)tok;
        in->i_fop = &aura_file_fops;
    }
    if (created) dget(d);            /* 新建时调用方需另一份引用(树保留一份) */
    return d;
}

/* 把 ISO 预置的 .aua 应用包（multiboot2 module）注册进内存 VFS，
   供 run_user_app / 任务栏动态发现与启动。
   注意：struct mb2_module / MB2_MAX_MODULES 的定义已收到 multiboot2.h
，这里不再重复定义，只引用模块表本体。 */
extern struct mb2_module g_mb2_modules[];
extern int g_mb2_module_count;

/* HDPK1 包魔数判定（路由与解包共用）。 */
static int is_hdpk1(const uint8_t *d, uint32_t sz) {
    return d && sz >= 6 && memcmp(d, "HDPK1\n", 6) == 0;
}

/* 「包仓库」格式：HDPK1 魔数 + 目录行("路径 长度") + 空行 + 顺序拼接的数据区。
   单模块承载多文件，规避 limine 约第 30 个模块后的截断。
   每条按含 '/' 的相对路径逐级注册，命令包与根文件系统包共用本实现。
   copy_data: 1=OWNED（复制到内核堆）；0=SHARED（借用包缓冲）。返回注册文件数。 */
static int register_pack_tree(const uint8_t *d, uint32_t sz, struct dentry *root, int copy_data) {
    if (!root || !is_hdpk1(d, sz)) {
        printk("K93: 包仓库魔数不符或根无效\n");
        return -1;
    }
    const char *p = (const char *)d + 6;
    const char *end = (const char *)d + sz;

    /* 扫目录区定位数据区起点: 逐行跳过, 遇空行(连续的 '\n')即数据区 */
    const char *q = p;
    while (q < end && *q != '\n') {
        while (q < end && *q != '\n') q++;
        if (q < end) q++;
    }
    if (q < end) q++;
    if (q >= end) { printk("K93: 包仓库目录解析失败\n"); return -1; }
    const uint8_t *data = (const uint8_t *)q;
    uint32_t data_left = (uint32_t)(end - q);

    uint32_t used = 0;
    int n = 0;
    while (p < end && *p != '\n') {
        /* 解析一行: "相对路径 长度" */
        const char *sp = p;
        while (sp < end && *sp != ' ' && *sp != '\n') sp++;
        if (sp >= end || *sp != ' ') break;
        int nl = (int)(sp - p);
        if (nl <= 0 || nl >= 192) break;
        char path[192];
        memcpy(path, p, nl);
        path[nl] = '\0';
        uint32_t len = 0;
        const char *np = sp + 1;
        while (np < end && *np >= '0' && *np <= '9') {
            uint32_t dig = (uint32_t)(*np - '0');
            /* 长度字段来自镜像、不可信，先拦十进制累乘溢出。
               原实现不设上界，len=0xFFFFFFFF 时只靠下面的 `used + len > data_left`
               拦截；used=1 时 1+0xFFFFFFFF 回绕成 0，检查通过，于是把一个 4GB 的
               「文件」以 SHARED 方式登记到几百字节的模块缓冲上，i_size 与实际底层
               缓冲脱节，之后任何 read 都会越界读到内核其它内存。 */
            if (len > (0xFFFFFFFFu - dig) / 10u) { len = 0xFFFFFFFFu; break; }
            len = len * 10u + dig;
            np++;
        }
        /* 用减法比较：used 恒 <= data_left，不会回绕；加法形式本身会溢出。 */
        if (len > data_left - used) break;
        /* 目录条目约定：路径以 '/' 结尾且长度为 0 —— 用于表达空目录。 */
        {
            int is_dir = 0;
            int plen = (int)strlen(path);
            if (plen > 0 && path[plen - 1] == '/' && len == 0) {
                path[--plen] = '\0';
                is_dir = 1;
            }
            if (plen > 0) {
                if (vfs_register_entry(path, (const void *)(data + used), len,
                                       is_dir, copy_data ? VFS_DATA_OWNED : VFS_DATA_SHARED)) {
                    if (!is_dir) iso_reg_add(path, (const void *)(data + used), len);
                    n++;
                }
            }
        }
        used += len;
        while (np < end && *np != '\n') np++;
        p = np + 1;
    }
    return n;
}


void install_iso_apps(void) {
    if (!root_dentry) { printk("K44: VFS root 未就绪\n"); return; }

    /* 模块 cmdline 即 VFS 相对路径：普通文件原样落位，HDPK1 包按条目自带路径解包。
       没有前缀特判，内核不认识"这是根"或"那是应用"。 */
    int installed = 0;
    for (int i = 0; i < g_mb2_module_count; i++) {
        const char *cl = g_mb2_modules[i].cmdline;
        if (!cl) continue;

        /* 内核只区分"可执行映像"与"文件"，不认识具体文件名/目录名。 */
        uint64_t sz = g_mb2_modules[i].size;
        if (sz == 0) continue;
        /* 扩展名只看 basename，目录名里的点不参与判定。 */
        const char *base = cl;
        for (const char *p = cl; *p; p++) if (*p == '/') base = p + 1;
        const char *dot = NULL;
        for (const char *p = base; *p; p++) if (*p == '.') dot = p;
        if (!dot) continue;

        /* 打包仓库按 HDPK1 魔数识别 —— 条目自带相对路径, 解包到根(与普通模块同一条通路)。 */
        if (is_hdpk1((const uint8_t *)(uintptr_t)g_mb2_modules[i].start, (uint32_t)sz)) {
            int pn = register_pack_tree((const uint8_t *)(uintptr_t)g_mb2_modules[i].start,
                                        (uint32_t)sz, root_dentry, 0);
            if (pn > 0) installed += pn;
            continue;
        }

        /* 普通文件借用 ISO 模块缓冲并持引用，避免注册期大块复制。 */
        {
            int data_own = VFS_DATA_SHARED;
            if (vfs_register_entry(cl, (const void *)(uintptr_t)g_mb2_modules[i].start,
                                   (uint32_t)sz, 0, data_own)) {
                printk("K65: 注册 %s (%u 字节) 来自 ISO 预置模块\n", cl, (uint32_t)sz);
                iso_reg_add(cl, (const void *)(uintptr_t)g_mb2_modules[i].start, (uint32_t)sz);
                installed++;
            } else {
                printk("K65: 注册失败 %s\n", cl);
            }
        }
    }
    printk("K44: ISO 预置应用包注册 %d 个\n", installed);
}

// ============================================================================
// 设备文件系统初始化
// ============================================================================

// 设备文件系统类型
static struct file_system_type devfs_type = {
    .name = "devfs",
    .fs_flags = 0,
    .mount = NULL,
    .kill_sb = NULL,
    .next = NULL
};

// 设备文件系统超级块
static struct super_block devfs_sb;
static struct dentry *devfs_root;

// 设备inode操作
static struct inode_operations devfs_inode_ops = {
    .lookup = NULL,
    .create = NULL,
    .mkdir = NULL,
    .rmdir = NULL,
};

// 设备文件操作
static struct file_operations devfs_file_ops = {
    .read = NULL,
    .write = NULL,
    .open = NULL,
    .release = NULL,
};

// 创建设备文件
int devfs_create_device(const char *name, int major, int minor, int type) {
    if (!devfs_root) return -1;
    
    struct inode *inode = kcalloc(1, sizeof(struct inode), GFP_KERNEL);
    if (!inode) return -1;
    
    /* '+' 优先级高于 '|'：原式等价 (0x10000+(major<<8))|minor，会把 minor OR 进基址。
       设备号编码须与下方 i_rdev 一致：基址 + ((major<<8)|minor)。 */
    inode->i_ino = 0x10000 + ((major << 8) | minor);
    inode->i_mode = (type == 0 ? S_IFCHR : S_IFBLK) | 0666;
    inode->i_rdev = (major << 8) | minor;
    inode->i_nlink = 1;
    atomic_init(&inode->i_count, 1);
    INIT_LIST_HEAD(&inode->i_hash);    /* iput 的 list_del 需要自链 */
    /* i_dentry 必须 INIT：list_add 会读 head->next，NULL 写入会破坏低内存。 */
    INIT_LIST_HEAD(&inode->i_dentry);
    INIT_LIST_HEAD(&inode->i_sb_list);
    INIT_LIST_HEAD(&inode->i_lru);
    inode->i_op = &devfs_inode_ops;
    inode->i_fop = &devfs_file_ops;
    
    struct dentry *dentry = kcalloc(1, sizeof(struct dentry), GFP_KERNEL);
    if (!dentry) {
        kfree(inode);
        return -1;
    }
    
    /* 补全 d_name.len/d_count/d_hash：缺 len 则 d_lookup 永不命中，
       缺 d_hash 则未入哈希表，缺 d_count 则计数错乱。 */
    dentry->d_name.name = strdup(name);
    if (!dentry->d_name.name) {
        kfree(dentry);
        kfree(inode);
        return -1;
    }
    dentry->d_name.len = strlen(name);
    dentry->d_name.hash = hash_string(name);
    atomic_init(&dentry->d_count, 1);
    dentry->d_inode = inode;
    dentry->d_parent = devfs_root;
    dentry->d_sb = &devfs_sb;
    INIT_LIST_HEAD(&dentry->d_subdirs);
    INIT_LIST_HEAD(&dentry->d_alias);
    INIT_LIST_HEAD(&dentry->d_child);
    list_add(&dentry->d_alias, &inode->i_dentry);
    list_add_tail(&dentry->d_child, &devfs_root->d_subdirs);
    /* 父子 ino 必须与 d_lookup 的算法一致：devfs 根已有 inode，子项不能按 pino=0 入桶。 */
    list_add(&dentry->d_hash,
             &dentry_hashtable[hash_dentry(
                 devfs_root->d_inode ? (uint32_t)devfs_root->d_inode->i_ino : 0, name)]);
    
    return 0;
}

// devfs初始化
int devfs_init(void) {
    // 初始化超级块
    memset(&devfs_sb, 0, sizeof(devfs_sb));
    devfs_sb.s_blocksize = BLOCK_SIZE;
    devfs_sb.s_type = &devfs_type;
    
    devfs_root = kcalloc(1, sizeof(struct dentry), GFP_KERNEL);
    if (!devfs_root) return -1;
    
    /* 根名字 strdup（dput 会 kfree），补 len/d_count */
    devfs_root->d_name.name = strdup("dev");
    if (!devfs_root->d_name.name) {
        kfree(devfs_root);
        devfs_root = NULL;
        return -1;
    }
    devfs_root->d_name.len = 3;
    devfs_root->d_name.hash = hash_string("dev");
    atomic_init(&devfs_root->d_count, 1);
    INIT_LIST_HEAD(&devfs_root->d_subdirs);
    INIT_LIST_HEAD(&devfs_root->d_alias);
    INIT_LIST_HEAD(&devfs_root->d_child);
    INIT_LIST_HEAD(&devfs_root->d_hash);
    devfs_root->d_sb = &devfs_sb;

    /* devfs 根需要真实目录 inode，否则挂到 VFS 根后路径遍历(/dev/tty)失败。 */
    {
        struct inode *ri = kcalloc(1, sizeof(struct inode), GFP_KERNEL);
        if (ri) {
            ri->i_ino = 0x10000000;
            ri->i_mode = S_IFDIR | 0755;
            ri->i_nlink = 2;
            ri->i_size = BLOCK_SIZE;
            ri->i_sb = &devfs_sb;
            ri->i_op = &devfs_inode_ops;
            INIT_LIST_HEAD(&ri->i_dentry);
            list_add(&devfs_root->d_alias, &ri->i_dentry);
            devfs_root->d_inode = ri;
        }
    }

    // 创建标准设备文件
    devfs_create_device("null", 1, 3, 0);    // 字符设备
    devfs_create_device("zero", 1, 5, 0);
    devfs_create_device("random", 1, 8, 0);
    devfs_create_device("console", 5, 1, 0);
    devfs_create_device("tty", 5, 0, 0);
    
    // 块设备
    devfs_create_device("sda", 8, 0, 1);     // 第一块硬盘
    devfs_create_device("sda1", 8, 1, 1);    // 第一分区
    
    /* 挂到主 VFS 根：父指针/d_child/d_hash 三个链表都要改，
       否则 ls 能遍历看到、lookup 却按哈希找不到。 */
    if (root_dentry && root_dentry->d_inode && devfs_root->d_inode) {
        INIT_LIST_HEAD(&devfs_root->d_child);
        INIT_LIST_HEAD(&devfs_root->d_hash);
        devfs_root->d_parent = root_dentry;
        list_add_tail(&devfs_root->d_child, &root_dentry->d_subdirs);
        list_add(&devfs_root->d_hash,
                 &dentry_hashtable[hash_dentry(root_dentry->d_inode->i_ino,
                                               devfs_root->d_name.name)]);
        printk("devfs: 已挂载到 /%s\n", devfs_root->d_name.name);
    }

    printk("devfs: 设备文件系统初始化完成\n");
    
    return 0;
}

// ============================================================================
// 内核打印函数
// ============================================================================

// ============================================================================
// 模块信息
// ============================================================================


// ==================== 系统调用实现 ====================

// 文件描述符表
#define MAX_FDS 256

/* 【fd 表进程化】原实现是【全系统一张】fd_table + 一张位图：任何两个任务/应用同时打开文件，
   就抢同一个 fd 号，close 时还会无条件释放对方仍在用的槽位 —— 表现为
   "读到的内容属于另一个文件"、"自己的 fd 突然 EBADF"，而 f_count 无人维护
   使引用计数形同虚设。这是多任务一旦启用就必然发生的数据损坏，不是偶发。
   现在按 prog_ctx 槽位（= 每任务进程上下文）分表：一进程一套 fd 表 + 位图。
     · 同进程内的嵌套调用（终端里再跑命令）仍共享一套 → 与既有语义完全一致；
     · 不同任务各自独立 → 互不可见、互不可关。
   表按需绑定，绑定关系与 prog_ctx 槽位同寿命，不额外制造泄漏；
   槽位用尽时退回 0 号表并限流告警（宁可退化，也不静默串到别人进程上）。 */
#define VFS_FD_SLOTS 16
struct fd_tab {
    uint32_t   key;                     /* 绑定的 prog_ctx 槽位 + 1；0 = 未绑定 */
    struct file files[MAX_FDS];
    atomic_int bitmap[8];               /* 256 位 */
};
static struct fd_tab g_fd_tabs[VFS_FD_SLOTS];

extern int aura_prog_slot(void);        /* aura加载器.c：本任务进程上下文槽位 */

/* 取本进程的 fd 表（首次使用时原子绑定到槽位，避免两个核重复绑定） */
static struct fd_tab *fdt(void) {
    /* 键取线程组号（进程号）：同一进程的多个线程必须共享 f_count 与
       fd 位图（POSIX：fd 表是进程资源）。无线程时 tgid==tid，等价于按任务分表；
       一旦 clone 线程落地，无需再动这里。tgid 为 0（早期/无任务）时回退 prog 槽。 */
    uint32_t tg = sched_current_tgid();
    uint32_t key = (tg ? tg : (uint32_t)aura_prog_slot()) + 1u;
    for (int i = 0; i < VFS_FD_SLOTS; i++)
        if (__atomic_load_n(&g_fd_tabs[i].key, __ATOMIC_ACQUIRE) == key)
            return &g_fd_tabs[i];
    for (int i = 0; i < VFS_FD_SLOTS; i++) {
        uint32_t expect = 0;
        if (__atomic_compare_exchange_n(&g_fd_tabs[i].key, &expect, key, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return &g_fd_tabs[i];
        if (expect == key) return &g_fd_tabs[i];   /* 期间被同进程的另一核绑定 */
    }
    {
        static int full_n = 0;
        if (full_n < 5) {
            full_n++;
            printk("[VFS] 警告: fd 表槽位(%d)用尽, prog_ctx=%u 退用 0 号表\n",
                   (int)VFS_FD_SLOTS, (unsigned)(key - 1));
        }
    }
    return &g_fd_tabs[0];
}

/* "判空 + 占位"必须原子：用 CAS 合并成一步，避免两方抢到同一个 fd。
   CAS 失败即 cur 被刷新，重新判断。 */
static int alloc_fd_in(struct fd_tab *t) {
    for (int i = 3; i < MAX_FDS; i++) {  // 0-2保留给stdin/stdout/stderr
        int word = i / 32;
        unsigned mask = 1u << (i % 32);
        unsigned cur = atomic_load(&t->bitmap[word]);
        /* 未占用则 CAS 抢占；本字已占用就跳过。 */
        while (!(cur & mask)) {
            if (atomic_compare_exchange_weak(&t->bitmap[word], &cur, cur | mask))
                return i;              /* 抢占成功，分配完成 */
            /* 失败：cur 已是他人写入的最新值，回到循环头部重新判断 */
        }
    }
    return -1;  // 无可用fd
}

static void free_fd_in(struct fd_tab *t, int fd) {
    if (fd < 0 || fd >= MAX_FDS) return;
    int word = fd / 32;
    int bit = fd % 32;
    /* 1u: fd%32==31 时 `1 << 31` 是 signed 溢出（C 未定义行为） */
    atomic_fetch_and(&t->bitmap[word], ~(1u << bit));
}

/* 枚举打开文件（供 lsof）：index 递增遍历，
   返回 1=已打开（路径/位置/标志经指针带回），0=未打开或越界。 */
int fd_enum(int index, char *path_out, int path_cap,
            unsigned long *pos_out, int *flags_out) {
    if (index < 0 || index >= MAX_FDS) return 0;
    int word = index / 32;
    int bit = index % 32;
    struct fd_tab *t = fdt();
    if (!(atomic_load(&t->bitmap[word]) & (1u << bit))) return 0;
    struct file *f = &t->files[index];
    /* 由 dentry 逐级上溯、前插拼出完整路径 */
    char tmp[512];
    int tn = 0;
    tmp[0] = '\0';
    struct dentry *d = f->f_path.dentry;
    while (d && d != root_dentry && d->d_name.name && d->d_name.name[0]) {
        const char *nm = d->d_name.name;
        int len = 0;
        while (nm[len]) len++;
        if (tn + len + 1 >= (int)sizeof(tmp) - 1) break;
        for (int i = tn; i >= 0; i--) tmp[i + len + 1] = tmp[i];   /* 后移腾位 */
        tmp[0] = '/';
        for (int i = 0; i < len; i++) tmp[1 + i] = nm[i];
        tn += len + 1;
        d = d->d_parent;
    }
    if (tn == 0) { tmp[0] = '/'; tmp[1] = '\0'; }
    if (path_out && path_cap > 0) {
        int n = 0;
        while (tmp[n] && n < path_cap - 1) { path_out[n] = tmp[n]; n++; }
        path_out[n] = '\0';
    }
    if (pos_out) *pos_out = (unsigned long)f->f_pos;
    if (flags_out) *flags_out = f->f_flags;
    return 1;
}

/* fd 是否处于打开状态：poll 用它区分"已登记对象"与"未打开句柄"。
   0-2 是控制台标准流（不占位图），始终视为打开。 */
int vfs_fd_is_open(int fd) {
    if (fd < 0 || fd >= MAX_FDS) return 0;
    if (fd < 3) return 1;
    struct fd_tab *t = fdt();
    return (atomic_load(&t->bitmap[fd / 32]) & (1u << (fd % 32))) ? 1 : 0;
}

/* 每任务 IO 统计（供 iotop）：按 tid 累计读写字节数。 */
extern uint32_t sched_current_tid(void);
#define IOS_MAX 32
static struct { uint32_t tid; uint64_t rd; uint64_t wr; } g_iostat[IOS_MAX];
static int g_iostat_n = 0;

static void iostat_add(uint32_t tid, int is_write, size_t n) {
    if (tid == 0 || n == 0) return;
    for (int i = 0; i < g_iostat_n; i++) {
        if (g_iostat[i].tid == tid) {
            if (is_write) g_iostat[i].wr += n;
            else          g_iostat[i].rd += n;
            return;
        }
    }
    if (g_iostat_n < IOS_MAX) {
        g_iostat[g_iostat_n].tid = tid;
        g_iostat[g_iostat_n].rd  = is_write ? 0 : n;
        g_iostat[g_iostat_n].wr  = is_write ? n : 0;
        g_iostat_n++;
    }
}

/* 枚举 IO 统计（供 iotop）。index 递增遍历，返回 1=有效。 */
int iostat_enum(int index, uint32_t *tid_out,
                unsigned long long *rd_out, unsigned long long *wr_out) {
    if (index < 0 || index >= g_iostat_n) return 0;
    if (tid_out) *tid_out = g_iostat[index].tid;
    if (rd_out)  *rd_out  = g_iostat[index].rd;
    if (wr_out)  *wr_out  = g_iostat[index].wr;
    return 1;
}

// 打开文件系统调用
int sys_open(const char *path, int flags, int mode) {
    /* 【errno 统一】本文件历史上有两种错误约定：多数 sys_* 返回 -errno，而 open 一路返回裸
       -1（应用侧 __errno 变成 1=EPERM）。依赖 ENOENT 做分支的逻辑（`rm -f`、
       存在性探测、`mkdir -p`）会全部走错分支且没有任何提示。统一为 -errno。 */
    if (!path || !*path || !root_dentry) return -2;      /* ENOENT */

    struct dentry *dentry = lookup_path(root_dentry, path);
    if (!dentry) dentry = vfs_iso_materialize(path);   /* ISO 预置文件兜底 */
    if (!dentry && (flags & O_CREAT)) {
        /* O_CREAT 落地：复用 sys_create_file（已含父目录解析与建 dentry/inode），
           再查一次拿 +1 引用。 */
        int cr = sys_create_file(path);
        if (cr == 0 || cr == -2) dentry = lookup_path(root_dentry, path);
        if (!dentry) return -2;                       /* ENOENT：父目录不存在 */
        if (cr == -2 && (flags & O_EXCL)) {   /* 已存在 + 独占创建 */
            dput(dentry);
            return -17;                       /* EEXIST */
        }
    }
    if (!dentry || !dentry->d_inode) { if (dentry) dput(dentry); return -2; }

    /* O_DIRECTORY / 目录写打开: 与 Linux 一致的拒绝方式 */
    if ((flags & O_DIRECTORY) && !S_ISDIR(dentry->d_inode->i_mode)) {
        dput(dentry); return -20;             /* ENOTDIR */
    }
    if (S_ISDIR(dentry->d_inode->i_mode) &&
        ((flags & O_RDWR) || (flags & O_WRONLY))) {
        dput(dentry); return -21;             /* EISDIR */
    }

    struct fd_tab *t = fdt();
    int fd = alloc_fd_in(t);
    if (fd < 0) {
        /* lookup_path 返回持有引用的 dentry，失败返回前必须归还。 */
        dput(dentry);
        return -23;                           /* ENFILE */
    }

    /* 打开期间必须持有 inode 引用：否则 unlink/rename 释放 inode 后，
       fd 仍指向已回收内存（read/lseek 即 UAF）。 */
    atomic_fetch_add(&dentry->d_inode->i_count, 1);

    t->files[fd].f_inode = dentry->d_inode;
    t->files[fd].f_path.dentry = dentry;
    t->files[fd].f_pos = 0;
    t->files[fd].f_flags = flags;
    t->files[fd].f_mode = mode;
    atomic_store(&t->files[fd].f_count, 1);   /* 引用计数从 1 起（close 归零才释放） */
    /* 必须真正实现 O_TRUNC / O_APPEND，否则 `>` 与 `>>` 等价，
       表现为静默数据丢失。 */
    if (flags & O_TRUNC) dentry->d_inode->i_size = 0;

    if (dentry->d_inode->i_fop && dentry->d_inode->i_fop->open) {
        int rc = dentry->d_inode->i_fop->open(dentry->d_inode, &t->files[fd]);
        if (rc != 0) {
            /* open 失败必须回滚 fd 与文件锁，并归还 dentry 引用。 */
            struct inode *fail_inode = dentry->d_inode;
            t->files[fd].f_inode = NULL;
            t->files[fd].f_path.dentry = NULL;
            atomic_store(&t->files[fd].f_count, 0);
            free_fd_in(t, fd);
            iput(fail_inode);                 /* 先还 inode, 再放 dentry(顺序无关但更稳) */
            dput(dentry);
            return rc;
        }
    }

    /* O_APPEND 的起始位置必须在 open() 之后设置：open 会把 f_pos 归 0，
       提前设置会让追加变回覆盖写。 */
    if (flags & O_APPEND)
        t->files[fd].f_pos = (long)dentry->d_inode->i_size;

    return fd;
}

// 关闭文件系统调用
int sys_close(int fd) {
    if (fd < 0 || fd >= MAX_FDS) return -9;           /* EBADF */
    
    struct fd_tab *t = fdt();
    struct file *file = &t->files[fd];
    if (!file->f_inode) return -9;                    /* EBADF */
    
    if (file->f_inode->i_fop && file->f_inode->i_fop->release) {
        file->f_inode->i_fop->release(file->f_inode, file);
    }
    
    struct inode *inode = file->f_inode;
    file->f_inode = NULL;
    /* 归还 sys_open 取得的 dentry 引用：漏还则 d_count 永不归零，
       文件删除后仍留在父目录链表里。引用必须成对：open 取，close 还。 */
    if (file->f_path.dentry) dput(file->f_path.dentry);
    file->f_path.dentry = NULL;
    /* 归还 inode 引用，与 dput 一起放开"打开期间钉住"的对象。 */
    if (inode) iput(inode);
    atomic_store(&file->f_count, 0);
    free_fd_in(t, fd);
    
    return 0;
}

// 读文件系统调用
ssize_t sys_read(int fd, void *buf, size_t count) {
    if (fd < 0 || fd >= MAX_FDS) return -9;           /* EBADF */
    if (!buf) return -14;                             /* EFAULT */

    struct fd_tab *t = fdt();
    struct file *file = &t->files[fd];
    if (!file->f_inode) return -9;
    
    if (file->f_inode->i_fop && file->f_inode->i_fop->read) {
        ssize_t r = file->f_inode->i_fop->read(file, buf, count, &file->f_pos);
        if (r > 0) iostat_add(sched_current_tid(), 0, (size_t)r);   /* 读计数 */
        return r;
    }
    
    return 0;
}

// 写文件系统调用
ssize_t sys_write(int fd, const void *buf, size_t count) {
    if (fd < 0 || fd >= MAX_FDS) return -9;           /* EBADF */
    if (!buf) return -14;                             /* EFAULT */

    struct fd_tab *t = fdt();
    struct file *file = &t->files[fd];
    if (!file->f_inode) return -9;

    if (file->f_inode->i_fop && file->f_inode->i_fop->write) {
        ssize_t r = file->f_inode->i_fop->write(file, buf, count, &file->f_pos);
        if (r > 0) iostat_add(sched_current_tid(), 1, (size_t)r);   /* 写计数 */
        return r;
    }

    /* 没有 write 实现时必须如实报错：返回 count 会谎报"已写入"，
       调用方会当作落盘成功，属最危险的静默失败。 */
    return -1;
}

// 文件定位系统调用
off_t sys_lseek(int fd, off_t offset, int whence) {
    if (fd < 0 || fd >= MAX_FDS) return -9;

    struct fd_tab *t = fdt();
    struct file *file = &t->files[fd];
    if (!file->f_inode) return -9;

    switch (whence) {
        case 0:  // SEEK_SET
            /* 负 offset 会变成巨大 loff_t（uint64），后续读写错乱 */
            if (offset < 0) return -22;
            file->f_pos = (loff_t)offset;
            break;
        case 1: {  // SEEK_CUR
            int64_t np = (int64_t)file->f_pos + offset;
            if (np < 0) return -22;
            file->f_pos = (loff_t)np;
            break;
        }
        case 2: {  // SEEK_END
            int64_t np = (int64_t)file->f_inode->i_size + offset;
            if (np < 0) return -22;
            file->f_pos = (loff_t)np;
            break;
        }
        default:
            return -22;
    }

    return (off_t)file->f_pos;
}

/* ==================== 模块总线注册（微内核化第二步） ====================
   VFS 的五个"元数据变更"入口挂到总线。选择这五个而不是 read/write：
   读写在调用方还有缓冲/重定向逻辑，先迁移语义最稳定的目录与文件操作，
   迁移完可用 mkdir/rm 命令直接验证。 */
#include "模块总线.h"

static long 文件_方法_建目录(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(文件_单路径请求) || !返 || 返长 < sizeof(文件_应答))
        return 总线_错_参数;
    文件_单路径请求 *问 = (文件_单路径请求 *)参;
    文件_应答 *答 = (文件_应答 *)返;
    答->结果 = sys_mkdir(问->路径);
    return 总线_成功;
}

static long 文件_方法_建文件(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(文件_单路径请求) || !返 || 返长 < sizeof(文件_应答))
        return 总线_错_参数;
    文件_单路径请求 *问 = (文件_单路径请求 *)参;
    文件_应答 *答 = (文件_应答 *)返;
    答->结果 = sys_create_file(问->路径);
    return 总线_成功;
}

static long 文件_方法_删文件(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(文件_单路径请求) || !返 || 返长 < sizeof(文件_应答))
        return 总线_错_参数;
    文件_单路径请求 *问 = (文件_单路径请求 *)参;
    文件_应答 *答 = (文件_应答 *)返;
    答->结果 = sys_unlink(问->路径);
    return 总线_成功;
}

static long 文件_方法_删目录(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(文件_单路径请求) || !返 || 返长 < sizeof(文件_应答))
        return 总线_错_参数;
    文件_单路径请求 *问 = (文件_单路径请求 *)参;
    文件_应答 *答 = (文件_应答 *)返;
    答->结果 = sys_rmdir(问->路径);
    return 总线_成功;
}

static long 文件_方法_重命名(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(文件_重命名请求) || !返 || 返长 < sizeof(文件_应答))
        return 总线_错_参数;
    文件_重命名请求 *问 = (文件_重命名请求 *)参;
    文件_应答 *答 = (文件_应答 *)返;
    答->结果 = sys_rename(问->旧路径, 问->新路径);
    return 总线_成功;
}

static const 模块方法表项 文件_方法表[] = {
    { 文件方法_建目录, 0, "建目录", 文件_方法_建目录 },
    { 文件方法_建文件, 0, "建文件", 文件_方法_建文件 },
    { 文件方法_删文件, 0, "删文件", 文件_方法_删文件 },
    { 文件方法_删目录, 0, "删目录", 文件_方法_删目录 },
    { 文件方法_重命名, 0, "重命名", 文件_方法_重命名 },
};

static const 模块服务描述 文件_服务描述 = {
    模块_文件, "文件系统", 文件_方法表, (uint32_t)(sizeof(文件_方法表)/sizeof(文件_方法表[0]))
};

int 文件系统模块注册总线(void) { return 模块总线_注册(&文件_服务描述); }

