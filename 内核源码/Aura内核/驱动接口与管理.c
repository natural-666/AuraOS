// ============================================================================
/* 注释规则：二字词语，四字成语，五字短语，极简明了，只述所为，不作解释。 */
// AuraOS 驱动接口与管理 v12.5：kobject/sysfs/uevent + device/class 模型
// ============================================================================

#include <stdint.h>

/* 驱动自注册与模块总线注册（定义在文件末尾） */
int 驱动管理模块注册总线(void);
int 驱动_自注册(const char *, int (*)(void), uint32_t, uint32_t, int);
#include <stdbool.h>
#include <stdatomic.h>
#include <string.h>
#include <stdarg.h>
#define __AURA_DRIVER__  // 启用驱动模型声明

// 驱动模块所需类型（与 Aura内核唯一总契约头.h 隔离，避免冲突）
#ifndef pm_message_t_defined
typedef unsigned int pm_message_t;
#define pm_message_t_defined
#endif
#ifndef u64_defined
typedef uint64_t u64;
#define u64_defined
#endif

#include "Aura内核唯一总契约头.h"  // Aura调度引擎 接口
#include "../驱动文件(x86-64)/fbcon.h"         /* fbcon_is_initialized：保护现有帧缓冲 */

// 串口调试输出宏：须与 内存探测.c/中断初始化.c 保持一致，否则链接失败
#ifndef COM1_OUTB
#define COM1_OUTB(val, port) \
    __asm__ __volatile__ ("outb %%al, %%dx" :: "a"(val), "d"(port))
#endif

// 前向声明（须与 Aura内核唯一总契约头.h 一致）
struct kset_uevent_ops;

// ============================================================================
// 覆盖 container_of：指针算术替代 offsetof（后者不支持含柔性数组的布局）
// ============================================================================
#ifdef container_of
#undef container_of
#endif
#define container_of(ptr, type, member) \
    ((type *)((char *)(ptr) - ((char *)&((type *)0)->member - (char *)0)))

// ============================================================================
// 缺失类型定义（最小化，仅含被使用的字段）
// ============================================================================

// atomic_t (原子计数器)
typedef atomic_int atomic_t;
typedef atomic_ulong atomic_ulong_t;
#ifndef atomic_ulong
#define atomic_ulong _Atomic(unsigned long)
#endif
#define ATOMIC_INIT(i)    (i)
static inline void atomic_set(atomic_t *v, int i) { atomic_store(v, i); }

// raw_spinlock_t
typedef atomic_flag raw_spinlock_t;

// resource_size_t
typedef uint64_t resource_size_t;

// phys_addr_t
typedef uint64_t phys_addr_t;

// phandle
typedef uint32_t phandle;

// fmode_t
typedef uint16_t fmode_t;

// __u8 / __u16 (基础类型)
typedef uint8_t __u8;
typedef uint16_t __u16;

// __init / __exit (初始化/清理标记，此处为空)
#ifndef __init
#define __init
#endif
#ifndef __exit
#define __exit
#endif

// 前向声明
struct inode;
struct seq_file;

// sysfs 前向声明（须先于 kobject_add）
struct attribute_group;  /* 前向声明 */
int sysfs_create_dir(struct kobject *kobj);
void sysfs_remove_dir(struct kobject *kobj);
int sysfs_create_groups(struct kobject *kobj, const struct attribute_group **groups);

// THIS_MODULE (内核模块当前模块指针)
#ifndef THIS_MODULE
#define THIS_MODULE ((struct module *)0)
#endif

// irqreturn_t (中断返回值类型)
#ifndef irqreturn_t
typedef int irqreturn_t;
#endif

// IRQ_WAKE_THREAD (唤醒中断线程)
#ifndef IRQ_WAKE_THREAD
#define IRQ_WAKE_THREAD    (1 << 1)
#endif

// IRQTF_STOP (中断线程停止标志)
#ifndef IRQTF_STOP
#define IRQTF_STOP         0x00000020
#endif

// no_llseek (空llseek实现)
#ifndef no_llseek
#define no_llseek NULL
#endif


// PCI_ANY_ID
#ifndef PCI_ANY_ID
#define PCI_ANY_ID (~0U)
#endif

// PCI_DEVICE：顺序初始化，避开 designated initializer 问题
#ifndef PCI_DEVICE
#define PCI_DEVICE(vendor, device) \
    { (vendor), (device), PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0UL }
#endif

// DMA_BIT_MASK (DMA位掩码)
#ifndef DMA_BIT_MASK
#define DMA_BIT_MASK(n)    (((n) >= 64) ? 0xFFFFFFFFFFFFFFFFULL : (((u64)1 << (n)) - 1))
#endif

// MKDEV (构造设备号)
#ifndef MKDEV
#define MKDEV(major, minor)  (((major) << 8) | (minor))
#endif

// ENODEV (无此设备)
#ifndef ENODEV
#define ENODEV              19
#endif

// inb / outb / inw / outw (IO端口操作)
/* 真实 x86 I/O 指令；空实现会使 PS/2 初始化必失败。in/out 需 CPL0。 */
#ifndef inb
static inline uint8_t inb(uint16_t port) {
    uint8_t v;
    __asm__ __volatile__("inb %%dx, %%al" : "=a"(v) : "d"(port));
    return v;
}
#endif
#ifndef outb
static inline void outb(uint16_t port, uint8_t val) {
    __asm__ __volatile__("outb %%al, %%dx" : : "a"(val), "d"(port));
}
#endif
#ifndef inw
static inline uint16_t inw(uint16_t port) {
    uint16_t v;
    __asm__ __volatile__("inw %%dx, %%ax" : "=a"(v) : "d"(port));
    return v;
}
#endif
#ifndef outw
static inline void outw(uint16_t port, uint16_t val) {
    __asm__ __volatile__("outw %%ax, %%dx" : : "a"(val), "d"(port));
}
#endif

// udelay (微秒延迟)
#ifndef udelay
extern void udelay(unsigned int us);
#endif

// vsnprintf / vprintf (变参格式化)
#ifndef vsnprintf
extern int vsnprintf(char *buf, size_t size, const char *fmt, va_list args);
#endif
#ifndef vprintf
extern int vprintf(const char *fmt, va_list args);
#endif

// atomic_inc / atomic_dec (原子增减)
#ifndef atomic_inc
static inline void atomic_inc(atomic_t *v) { atomic_fetch_add(v, 1); }
#endif
#ifndef atomic_dec
static inline void atomic_dec(atomic_t *v) { atomic_fetch_sub(v, 1); }
#endif

// list_for_each_entry_safe (安全链表遍历)
#ifndef list_for_each_entry_safe
#define list_for_each_entry_safe(pos, n, head, member) \
    for (pos = list_entry((head)->next, typeof(*pos), member), \
         n = list_entry(pos->member.next, typeof(*pos), member); \
         &pos->member != (head); \
         pos = n, n = list_entry(n->member.next, typeof(*n), member))
#endif

// irq_to_desc (中断号转描述符)
#ifndef irq_to_desc
static inline struct irq_desc *irq_to_desc(unsigned int irq) { return NULL; }
#endif

// pci_set_master (设置PCI主设备模式)
#ifndef pci_set_master
static inline void pci_set_master(struct pci_dev *dev) { (void)dev; }
#endif

// hlist_node / hlist_head
struct hlist_node {
    struct hlist_node *next, **pprev;
};
struct hlist_head {
    struct hlist_node *first;
};

// rb_node (红黑树节点)
struct rb_node {
    struct rb_node *rb_parent;
    struct rb_node *rb_right;
    struct rb_node *rb_left;
    struct list_head rb_node;  // 用于链表嵌入
};

// rb_root (红黑树根)
struct rb_root {
    struct rb_node *rb_node;
};

#define RB_ROOT (struct rb_root) { NULL }

// lock_class_key / lockdep_map (锁调试，空实现)
struct lock_class_key { int dummy; };
struct lockdep_map { int dummy; };

// timer_list (定时器)
struct timer_list {
    struct list_head entry;
    void (*function)(struct timer_list *);
    unsigned long expires;
    int flags;
};

// module (内核模块)
struct module { int dummy; };

// probe_type
enum probe_type {
    PROBE_DEFAULT,
    PROBE_FORCE_SYNCHRONOUS,
    PROBE_FORCE_ASYNC,
};

// __percpu / __rcu (标记，忽略)
#define __percpu
#define __rcu
#define __iomem
#define __user

// IO_SPACE_LIMIT
#ifndef IO_SPACE_LIMIT
#define IO_SPACE_LIMIT  0xffff
#endif

// irq_common_data (中断公共数据)
struct irq_common_data {
    unsigned int __percpu *kstat_irqs;
    void *parent_data;
};

// task_struct (任务结构，最小化)
struct task_struct {
    int pid;
    void *stack;
    int state;
};

// tasklet_struct (小任务结构，最小化)
struct tasklet_struct {
    struct tasklet_struct *next;
    unsigned long state;
    atomic_int count;
    void (*func)(unsigned long);
    unsigned long data;
};

// proc_dir_entry (proc文件系统目录项)
struct proc_dir_entry {
    const char *name;
    int mode;
    void *data;
};

// scatterlist (分散聚集列表)
struct scatterlist {
    unsigned long page_link;
    unsigned int offset;
    unsigned int length;
    dma_addr_t dma_address;
};

// dma_async_tx_descriptor (DMA异步传输描述符)
struct dma_async_tx_descriptor {
    void (*callback)(void *param);
    void *callback_param;
};

// dma_chan_dev (DMA通道设备)
struct dma_chan_dev {
    struct device *dev;
    int chancnt;
};

// dma_client (DMA客户端)
struct dma_client {
    struct list_head channels;
    int (*dma_chan_filter)(struct dma_chan *chan, void *filter_param);
};

// urb (USB请求块)
struct urb {
    void *hcpriv;
    struct usb_device *dev;
    unsigned int pipe;
    int status;
    unsigned int transfer_flags;
    void *transfer_buffer;
    dma_addr_t transfer_dma;
    int transfer_buffer_length;
    int actual_length;
    unsigned char *setup_packet;
};

// usb_interface (USB接口)
struct usb_interface {
    struct usb_device *usb_dev;
    struct device *dev;
    unsigned int altsetting;
    unsigned int num_altsetting;
    void *driver_data;
};

// usb_device_descriptor (USB设备描述符)
struct usb_device_descriptor {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
};

// usb_device_id (USB设备ID)
struct usb_device_id {
    uint16_t match_flags;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice_lo;
    uint16_t bcdDevice_hi;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bInterfaceClass;
    uint8_t  bInterfaceSubClass;
    uint8_t  bInterfaceProtocol;
    uint8_t  bInterfaceNumber;
};

// pci_device_id (PCI设备ID)
struct pci_device_id {
    uint32_t vendor;
    uint32_t device;
    uint32_t subvendor;
    uint32_t subdevice;
    uint32_t class_val;
    uint32_t class_mask;
    unsigned long driver_data;
};

// 平台_设备号 (平台设备ID)
struct 平台_设备号 {
    char name[20];
    unsigned long driver_data;
};

// pcie_reset_state (PCIe复位状态)
enum pcie_reset_state {
    pcie_no_reset,
    pcie_warm_reset,
    pcie_hot_reset,
    pcie_deassert_reset,
};

// dev_pm_info (设备电源管理信息)
struct dev_pm_info {
    unsigned int can_wakeup:1;
    unsigned int async_suspend:1;
    unsigned int is_prepared:1;
    unsigned int is_suspended:1;
    unsigned int is_noirq_suspended:1;
    unsigned int is_late_suspended:1;
    unsigned int ignore_children:1;
    unsigned int early_init:1;
    unsigned int direct_complete:1;
    pm_message_t power_state;
    void *subsys_data;
    struct completion *completion;
};

// completion (完成量)
struct completion {
    unsigned int done;
};

// dev_archdata (架构相关设备数据)
struct dev_archdata {
    void *iommu;
};

// dev_msi_info (MSI信息)
struct dev_msi_info {
    void *平台_数据;
};

// dev_pin_info (引脚信息)
struct dev_pin_info {
    void *p;
};

// dma_map_ops (DMA映射操作)
struct dma_map_ops {
    void *(*alloc)(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t gfp);
    void (*free)(struct device *dev, size_t size, void *cpu_addr, dma_addr_t dma_handle);
};

// bus_dma_region (总线DMA区域)
struct bus_dma_region {
    uint64_t cpu_start;
    uint64_t dma_start;
    uint64_t size;
    unsigned int offset;
};

// device_dma_parameters (设备DMA参数)
struct device_dma_parameters {
    unsigned int max_segment_size;
    unsigned int segment_boundary_mask;
};

// dma_coherent_mem (DMA一致性内存)
struct dma_coherent_mem {
    void *virt_base;
    dma_addr_t device_base;
    int size;
    int flags;
};

// cma (连续内存分配器)
struct cma {
    unsigned long base_pfn;
    unsigned long count;
    struct mutex lock;
};

// iommu_group (IOMMU组)
struct iommu_group {
    int id;
};

// iommu_fwspec (IOMMU固件规范)
struct iommu_fwspec {
    unsigned int num_ids;
    uint32_t ids[1];
};

// dev_iommu (设备IOMMU)
struct dev_iommu {
    struct iommu_group *group;
    struct iommu_fwspec *fwspec;
};

// ============================================================================
// kobject / kset 核心机制
// ============================================================================

#define KOBJ_NAME_LEN       64
#define MAX_KOBJECTS        2048
#define MAX_KSETS           64
#define MAX_SYSFS_ENTRIES   4096

// 前向声明
struct kernfs_node;

// kobject类型
struct kobj_type {
    void (*release)(struct kobject *kobj);
    const struct sysfs_ops *sysfs_ops;
    const struct attribute_group **default_groups;
};

// 属性结构
struct attribute {
    const char *name;
    umode_t mode;
};

struct attribute_group {
    const char *name;
    umode_t (*is_visible)(struct kobject *, struct attribute *, int);
    struct attribute **attrs;
    struct bin_attribute **bin_attrs;
};

// sysfs操作
struct sysfs_ops {
    ssize_t (*show)(struct kobject *kobj, struct attribute *attr, char *buf);
    ssize_t (*store)(struct kobject *kobj, struct attribute *attr, const char *buf, size_t count);
};

// kobject - 内核对象基础
struct kobject {
    const char *name;
    struct list_head entry;
    struct kobject *parent;
    struct kset *kset;
    const struct kobj_type *ktype;
    struct kernfs_node *sd;     // sysfs目录节点
    atomic_t refcount;
    unsigned int c_state_inited:1;
    unsigned int c_state_in_fs:1;
    unsigned int c_state_uevent_add:1;
    unsigned int c_state_uevent_rm:1;
};

// kset - kobject集合
struct kset {
    struct list_head list;
    spinlock_t list_lock;
    struct kobject kobj;
    const struct kset_uevent_ops *uevent_ops;
};

// uevent 操作定义
#ifndef _KSET_UEVENT_OPS_DEFINED
struct kset_uevent_ops {
    int (* const filter)(const struct kobject *kobj);
    const char *(* const name)(const struct kobject *kobj);
    int (* const uevent)(const struct kobject *kobj, struct kobj_uevent_env *env);
};
#define _KSET_UEVENT_OPS_DEFINED
#endif

// uevent环境
#define KOBJ_UEVENT_ENV_SIZE    4096
#define KOBJ_UEVENT_NUM_ENVP    64

#ifndef _KOBJ_UEVENT_ENV_DEFINED
struct kobj_uevent_env {
    char *envp[KOBJ_UEVENT_NUM_ENVP];
    int envp_idx;
    char buf[KOBJ_UEVENT_ENV_SIZE];
    int buflen;
};
#define _KOBJ_UEVENT_ENV_DEFINED
#endif

// klist 内核链表（须先于 driver_private 定义）
struct klist_node {
    void *n_prev;
    void *n_next;
};
struct klist {
    struct list_head k_list;
    void (*get)(struct klist_node *);
    void (*put)(struct klist_node *);
};

// driver_private (驱动私有数据)
struct driver_private {
    struct kobject kobj;
    struct klist klist_devices;
    struct klist_node knode_bus;
    struct list_head knode_driver;
    struct module *owner;
};

// subsys_private (子系统私有数据)
struct subsys_private {
    struct kset subsys;
    struct kset *devices_kset;
    struct klist klist_devices;
    struct klist_node knode_subsys;
    struct mutex mutex;
    struct kset class_subsys;
    struct list_head class_devices;
    struct list_head class_interfaces;
};

// device_private (设备私有数据)
struct device_private {
    struct list_head knode_driver;
    struct list_head knode_bus;
    struct list_head knode_device;
    struct list_head class_node;
    struct list_head deferred_probe;
    struct device *device;
};

// resource 资源（须先于 pci_bus 定义）
struct resource {
    resource_size_t start;
    resource_size_t end;
    const char      *name;
    unsigned long   flags;
    unsigned long   desc;
    struct resource *parent;
    struct resource *sibling;
    struct resource *child;
};

// pci_slot (PCI插槽)
struct pci_slot {
    struct kobject kobj;
    struct pci_bus *bus;
    int number;
};

// pci_bus (PCI总线)
struct pci_bus {
    struct list_head node;
    struct pci_bus *parent;
    struct list_head children;
    struct list_head devices;
    struct pci_dev *self;
    struct resource *resource[4];
    struct list_head slots;
    struct resource busn_res;
    unsigned char primary;
    unsigned char secondary;
    unsigned char subordinate;
    unsigned char max_bus_speed;
};

// cdev (字符设备)
struct cdev {
    struct kobject kobj;
    struct module *owner;
    const struct file_operations *ops;
    struct list_head list;
    dev_t dev;
    unsigned int count;
};

// block_device (块设备)
struct block_device {
    dev_t bd_dev;
    int bd_openers;
    void *bd_holder;
    int bd_holders;
    struct block_device *bd_contains;
    unsigned int bd_block_size;
    struct gendisk *bd_disk;
    struct list_head bd_list;
    int bd_read_only;
};

// gendisk (磁盘)
struct gendisk {
    int major;
    int first_minor;
    int minors;
    char disk_name[32];
    struct block_device *part0;
    const struct block_device_operations *fops;
    struct request_queue *queue;
    struct disk_part_tbl *part_tbl;
    void *private_data;
    int flags;
};

// queue_limits（须先于 request_queue 定义）
struct queue_limits {
    unsigned int logical_block_size;
    unsigned int max_hw_sectors;
    unsigned int max_segments;
    unsigned int max_segment_size;
    unsigned int physical_block_size;
    unsigned int io_min;
    unsigned int io_opt;
    unsigned short max_discard_sectors;
    unsigned short max_hw_discard_sectors;
    unsigned int max_write_zeroes_sectors;
    unsigned int max_zone_append_sectors;
    unsigned int chunk_sectors;
    unsigned int max_sectors;
    unsigned short seg_boundary_mask;
    unsigned short virt_boundary_mask;
};

// request_queue (请求队列)
struct request_queue {
    struct kobject kobj;
    struct request_queue *queue;
    void *queuedata;
    struct queue_limits limits;
};

// block_device_operations (块设备操作)
struct block_device_operations {
    int (*open)(struct block_device *, fmode_t);
    void (*release)(struct gendisk *, fmode_t);
    int (*ioctl)(struct block_device *, fmode_t, unsigned, unsigned long);
    int (*compat_ioctl)(struct block_device *, fmode_t, unsigned, unsigned long);
};

// data_chunk（须先于 dma_interleaved_template 定义）
struct data_chunk {
    size_t size;
    size_t icg;
};

// dma_interleaved_template
struct dma_interleaved_template {
    unsigned int frame_size;
    unsigned int numf;
    size_t src_start;
    size_t dst_start;
    struct data_chunk sgl[];
};

// dma_slave_config
struct dma_slave_config {
    int direction;
    unsigned long addr;
    unsigned int addr_width;
    unsigned int maxburst;
    unsigned int slave_id;
};

// dma_tx_state
struct dma_tx_state {
    unsigned int last;
    unsigned int used;
    unsigned int residue;
};

// dma_cookie_t
typedef int dma_cookie_t;

// dma_status
enum dma_status {
    DMA_COMPLETE,
    DMA_IN_PROGRESS,
    DMA_PAUSED,
    DMA_ERROR,
};

// dma_residue_granularity
enum dma_residue_granularity {
    DMA_RESIDUE_GRANULARITY_DESCRIPTOR,
    DMA_RESIDUE_GRANULARITY_SEGMENT,
    DMA_RESIDUE_GRANULARITY_BURST,
};

// dma_transfer_direction
enum dma_transfer_direction {
    DMA_MEM_TO_DEV,
    DMA_DEV_TO_MEM,
    DMA_DEV_TO_DEV,
    DMA_TRANS_NONE,
};

// dma_slave_caps
struct dma_slave_caps {
    unsigned int src_addr_widths;
    unsigned int dst_addr_widths;
    unsigned int directions;
    unsigned int max_burst;
    unsigned int cmd_pause;
    unsigned int cmd_terminate;
};

// sum_check_flags
enum sum_check_flags {
    SUM_CHECK_P,
    SUM_CHECK_Q,
};

// kobject_action
enum kobject_action {
    KOBJ_ADD,
    KOBJ_REMOVE,
    KOBJ_CHANGE,
    KOBJ_MOVE,
    KOBJ_ONLINE,
    KOBJ_OFFLINE,
    KOBJ_BIND,
    KOBJ_UNBIND,
};

// irqchip_irq_state
enum irqchip_irq_state {
    IRQCHIP_STATE_PENDING,
    IRQCHIP_STATE_ACTIVE,
    IRQCHIP_STATE_MASKED,
};

// file_operations（最小化，须与 文件系统模块.c 兼容）
struct dir_context;
struct kiocb;
struct iov_iter;
struct poll_table_struct;
struct file_lock;
struct pipe_inode_info;
typedef unsigned int __poll_t;
typedef int fl_owner_t;
struct file_operations {
    struct module *owner;
    loff_t (*llseek)(struct file *, loff_t, int);
    ssize_t (*read)(struct file *, char *, size_t, loff_t *);
    ssize_t (*write)(struct file *, const char *, size_t, loff_t *);
    ssize_t (*read_iter)(struct kiocb *, struct iov_iter *);
    ssize_t (*write_iter)(struct kiocb *, struct iov_iter *);
    int (*iopoll)(struct kiocb *kiocb, bool spin);
    int (*iterate_shared)(struct file *, struct dir_context *);
    __poll_t (*poll)(struct file *, struct poll_table_struct *);
    long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
    long (*compat_ioctl)(struct file *, unsigned int, unsigned long);
    int (*mmap)(struct file *, void *);
    int (*open)(struct inode *, struct file *);
    int (*flush)(struct file *, fl_owner_t id);
    int (*release)(struct inode *, struct file *);
    int (*fsync)(struct file *, loff_t, loff_t, int);
    int (*fasync)(int, struct file *, int);
    int (*lock)(struct file *, int, struct file_lock *);
    ssize_t (*sendpage)(struct file *, struct page *, int, size_t, loff_t *, int);
    unsigned long (*get_unmapped_area)(struct file *, unsigned long, unsigned long, unsigned long, unsigned long);
    int (*check_flags)(int);
    int (*flock)(struct file *, int, struct file_lock *);
    ssize_t (*splice_write)(struct pipe_inode_info *, struct file *, loff_t *, size_t, unsigned int);
    ssize_t (*splice_read)(struct file *, loff_t *, struct pipe_inode_info *, size_t, unsigned int);
    void (*setlease)(struct file *, long, struct file_lock **, void **);
    long (*fallocate)(struct file *file, int mode, loff_t offset, loff_t len);
    void (*show_fdinfo)(struct seq_file *m, struct file *f);
    int (*ioctl)(struct file *, unsigned int, unsigned long);
    int (*iterate)(struct file *, struct dir_context *);
};

// inode (最小化定义)
struct inode {
    umode_t i_mode;
    dev_t i_rdev;
    unsigned long i_ino;
    loff_t i_size;
    const struct file_operations *i_fop;
    void *i_private;
};

// file (最小化定义)
struct file {
    struct inode *f_inode;
    const struct file_operations *f_op;
    unsigned int f_flags;
    loff_t f_pos;
    void *private_data;
};

// sk_buff / sk_buff_head 唯一定义于 网络核心.h（勿在本文件重复定义）
// 原与 网络协议栈模块.c 双定义布局不一致导致收包失败；现由 _Static_assert 钉死偏移。
#include "网络核心.h"

// IFNAMSIZ
#ifndef IFNAMSIZ
#define IFNAMSIZ  16
#endif

// MAX_ADDR_LEN
#ifndef MAX_ADDR_LEN
#define MAX_ADDR_LEN  32
#endif

// __LINK_STATE_XOFF
#define __LINK_STATE_XOFF  0

// netdev_tx_t
typedef enum {
    NETDEV_TX_OK = 0,
    NETDEV_TX_BUSY,
} netdev_tx_t;

// netdev_features_t
typedef uint64_t netdev_features_t;

// __be16
typedef uint16_t __be16;

// __XDP_MODE_MAX
#define __XDP_MODE_MAX  3

// net_device_stats
struct net_device_stats {
    unsigned long rx_packets;
    unsigned long tx_packets;
    unsigned long rx_bytes;
    unsigned long tx_bytes;
    unsigned long rx_errors;
    unsigned long tx_errors;
    unsigned long rx_dropped;
    unsigned long tx_dropped;
    unsigned long multicast;
    unsigned long collisions;
    unsigned long rx_length_errors;
    unsigned long rx_over_errors;
    unsigned long rx_crc_errors;
    unsigned long rx_frame_errors;
    unsigned long rx_fifo_errors;
    unsigned long rx_missed_errors;
    unsigned long tx_aborted_errors;
    unsigned long tx_carrier_errors;
    unsigned long tx_fifo_errors;
    unsigned long tx_heartbeat_errors;
    unsigned long tx_window_errors;
    unsigned long rx_compressed;
    unsigned long tx_compressed;
};

// 网络辅助函数
static inline void skb_queue_head_init(struct sk_buff_head *list) {
    list->next = list->prev = (struct sk_buff *)list;
    list->qlen = 0;
}
static inline void skb_queue_tail(struct sk_buff_head *list, struct sk_buff *skb) {
    (void)list; (void)skb;
}
static inline struct sk_buff *skb_dequeue(struct sk_buff_head *list) {
    (void)list; return NULL;
}
static inline void skb_queue_purge(struct sk_buff_head *list) {
    (void)list;
}

// 网络字节序转换
static inline uint16_t htons(uint16_t v) { return (v >> 8) | (v << 8); }
static inline uint16_t ntohs(uint16_t v) { return htons(v); }
static inline uint32_t htonl(uint32_t v) { return ((v>>24)&0xFF)|((v>>8)&0xFF00)|((v<<8)&0xFF0000)|((v<<24)&0xFF000000); }
static inline uint32_t ntohl(uint32_t v) { return htonl(v); }

// min/max
#define min(a, b)   ((a) < (b) ? (a) : (b))
#define max(a, b)   ((a) > (b) ? (a) : (b))

// MAJOR/MINOR
#define MAJOR(dev)  ((dev) >> 8)
#define MINOR(dev)  ((dev) & 0xFF)

// 前向声明（不完整类型，仅作指针用）
struct pci_dev;
struct pci_bus;
struct pci_slot;
struct pci_driver;
struct pci_vpd;
struct pci_sriov;
struct pci_ats;
struct pci_pasid;
struct dma_device;
struct irq_domain;
struct irq_affinity_notify;
struct callback_head {
    void (*func)(struct callback_head *head);
    struct callback_head *next;
};
struct seq_file;
struct msi_msg;
struct cpumask;
struct iommu_ops;
struct dev_pm_domain;
struct device_type;
struct fwnode_operations;
struct bin_attribute;
struct napi_struct;
struct bio;
struct page;
struct netdev_queue;
struct Qdisc;

// dev_pm_ops (设备电源管理操作，最小化定义)
struct dev_pm_ops {
    int (*suspend)(struct device *dev);
    int (*resume)(struct device *dev);
    int (*freeze)(struct device *dev);
    int (*thaw)(struct device *dev);
    int (*poweroff)(struct device *dev);
    int (*restore)(struct device *dev);
    int (*suspend_late)(struct device *dev);
    int (*resume_early)(struct device *dev);
    int (*freeze_late)(struct device *dev);
    int (*thaw_early)(struct device *dev);
    int (*poweroff_late)(struct device *dev);
    int (*restore_early)(struct device *dev);
    int (*suspend_noirq)(struct device *dev);
    int (*resume_noirq)(struct device *dev);
    int (*freeze_noirq)(struct device *dev);
    int (*thaw_noirq)(struct device *dev);
    int (*poweroff_noirq)(struct device *dev);
    int (*restore_noirq)(struct device *dev);
    int (*runtime_suspend)(struct device *dev);
    int (*runtime_resume)(struct device *dev);
    int (*runtime_idle)(struct device *dev);
};

// of_device_id (设备树匹配ID)
struct of_device_id {
    char compatible[128];
    const void *data;
};

// acpi_device_id (ACPI设备ID)
struct acpi_device_id {
    char id[16];
    unsigned long driver_data;
};

// device_id (通用设备ID)
struct device_id {
    const char *name;
    unsigned long driver_data;
};

// disk_part_tbl (磁盘分区表)
struct hd_struct {
    struct list_head rcu_head;
    int partno;
};

struct disk_part_tbl {
    int len;
    struct hd_struct **part;
};

struct bpf_prog;
struct iw_handler_def;
struct iw_public_data;
struct ethtool_ops;
struct forwarding_accel_ops;
struct header_ops;
struct ndisc_ops;
struct wireless_dev;
struct wpan_dev;
struct mpls_dev;
struct dst_ops;
struct phy_device;
struct sfp_bus;
struct garp_port;
struct mrp_port;
struct net;
struct neigh_parms;
struct rtnl_link_ops;
struct dcbnl_rtnl_ops;
struct udp_tunnel_nic_info;
struct udp_tunnel_nic;
struct mini_Qdisc;
struct dev_ifalias;
struct netdev_rx_queue;
struct net_device_core_stats;
struct net_device_ops_extended;
struct rtnl_link_stats64;
struct netdev_bpf;
struct ip_tunnel_parm;
struct devlink_port;
struct netpoll_info;
struct ifreq;
struct ifmap;
struct xdp_metadata_ops;
struct xsk_buff_pool;
struct bpf_mprog_entry;
struct xdp_dev_bulk_queue;
struct disk_events;
struct badblocks;
struct blk_holder_ops;
struct hd_geometry;
struct in_device;
struct dn_dev;
struct inet6_dev;
struct devnet_queue;
struct pcpu_lstats;
struct pcpu_sw_netstats;
struct pcpu_dstats;
struct ifla_vf_info;
struct ifla_vf_stats;
struct nlattr;
struct netlink_ext_ack;
struct xdp_frame;
struct xdp_buff;
struct netdev_phys_item_id;
struct sock;
struct kobj_ns_type_operations;
enum tc_setup_type { TC_SETUP_NONE };
typedef void (*irq_flow_handler_t)(unsigned int irq, struct irq_desc *desc);

// kuid_t / kgid_t
typedef uint32_t kuid_t;
typedef uint32_t kgid_t;

// report_zones_cb
struct zone_report { int dummy; };
typedef int (*report_zones_cb)(struct zone_report *report, void *data);

// enum req_op
enum req_op {
    REQ_OP_READ,
    REQ_OP_WRITE,
    REQ_OP_FLUSH,
    REQ_OP_DISCARD,
    REQ_OP_SECURE_ERASE,
    REQ_OP_ZONE_RESET,
    REQ_OP_WRITE_ZEROES,
    REQ_OP_ZONE_OPEN,
    REQ_OP_ZONE_CLOSE,
    REQ_OP_ZONE_FINISH,
    REQ_OP_ZONE_APPEND,
};

// enum blk_unique_id
enum blk_unique_id {
    BLK_UID_NONE,
    BLK_UID_T10,
    BLK_UID_EUI64,
    BLK_UID_NAA,
};

// strdup (POSIX, 裸机环境需要)
extern char *strdup(const char *s);

// rx_handler_func_t
typedef struct sk_buff *(*rx_handler_func_t)(struct sk_buff *skb);

// 全局kobject/kset管理
static struct kobject kobject_list[MAX_KOBJECTS];
static atomic_t kobject_count = 0;
static struct kset *kset_list[MAX_KSETS];
static int kset_count = 0;

// 内核kset根节点
static struct kset *kernel_kset = NULL;
static struct kset *devices_kset = NULL;
static struct kset *drivers_kset = NULL;
static struct kset *module_kset = NULL;

// kobject初始化
void kobject_init(struct kobject *kobj, const struct kobj_type *ktype) {
    if (!kobj) return;

    /* 勿整体 memset —— 会清掉调用者已设的 name（→ sysfs 显示 /sys/(null)）。
       仅首次初始化建链并设 refcount，name 由 set_name/put 管理。 */
    if (!kobj->c_state_inited) {
        INIT_LIST_HEAD(&kobj->entry);
        atomic_set(&kobj->refcount, 1);
    }
    kobj->ktype = ktype;
    kobj->c_state_inited = 1;
}

// 设置kobject名称
int kobject_set_name(struct kobject *kobj, const char *name) {
    if (!kobj || !name) return -EINVAL;
    
    kobj->name = strdup(name);
    if (!kobj->name) return -ENOMEM;
    
    return 0;
}

// 获取kobject名称
const char *kobject_name(const struct kobject *kobj) {
    return kobj ? kobj->name : NULL;
}

// 增加引用计数
struct kobject *kobject_get(struct kobject *kobj) {
    if (kobj && atomic_fetch_add(&kobj->refcount, 1) == 0) {
    }
    return kobj;
}

// 减少引用计数
void kobject_put(struct kobject *kobj) {
    if (!kobj) return;
    
    if (atomic_fetch_sub(&kobj->refcount, 1) == 1) {
        // 最后一个引用：释放
        /* 先摘 name 再回调 release：release 常把包含 kobj 的宿主对象整个释放，
           之后再读 kobj->name 就是读已释放内存，可能二次 kfree 或踩坏复用对象。 */
        const char *name = kobj->name;
        kobj->name = NULL;
        kobj->c_state_inited = 0;
        if (kobj->ktype && kobj->ktype->release) {
            kobj->ktype->release(kobj);
        }
        kfree((void *)name);
    }
}

// 添加kobject到父对象
int kobject_add(struct kobject *kobj, struct kobject *parent, const char *fmt, ...) {
    if (!kobj || !kobj->c_state_inited) return -EINVAL;
    
    va_list args;
    char name[KOBJ_NAME_LEN];
    
    va_start(args, fmt);
    vsnprintf(name, sizeof(name), fmt, args);
    va_end(args);
    
    if (!kobj->name) {
        kobject_set_name(kobj, name);
    }
    
    kobj->parent = parent;
    
    // 添加到 sysfs
    if (sysfs_create_dir(kobj)) {
        printk("kobject: 创建sysfs目录失败 %s\n", kobject_name(kobj));
        return -ENOMEM;
    }
    
    kobj->c_state_in_fs = 1;
    
    if (kobj->ktype && kobj->ktype->default_groups) {
        sysfs_create_groups(kobj, kobj->ktype->default_groups);
    }
    
    return 0;
}

// 初始化并添加kobject
int kobject_init_and_add(struct kobject *kobj, const struct kobj_type *ktype,
                         struct kobject *parent, const char *fmt, ...) {
    va_list args;
    char name[KOBJ_NAME_LEN];
    
    va_start(args, fmt);
    vsnprintf(name, sizeof(name), fmt, args);
    va_end(args);
    
    kobject_init(kobj, ktype);
    return kobject_add(kobj, parent, "%s", name);
}

// 从sysfs移除kobject
void kobject_del(struct kobject *kobj) {
    if (!kobj) return;
    
    sysfs_remove_dir(kobj);
    kobj->c_state_in_fs = 0;
}

// 创建并添加kobject (简化版)
struct kobject *kobject_create_and_add(const char *name, struct kobject *parent) {
    struct kobject *kobj = kcalloc(1, sizeof(*kobj), GFP_KERNEL);
    if (!kobj) return NULL;
    
    if (kobject_init_and_add(kobj, NULL, parent, "%s", name)) {
        kfree(kobj);
        return NULL;
    }
    
    return kobj;
}

// kset初始化
void kset_init(struct kset *kset) {
    if (!kset) return;

    /* 勿整体 memset —— 会清掉调用者预设的 name/uevent_ops；已由 kcalloc 清零。 */
    INIT_LIST_HEAD(&kset->list);
    spin_lock_init(&kset->list_lock);
    kobject_init(&kset->kobj, NULL);
}

// 注册kset
int kset_register(struct kset *kset) {
    if (!kset) return -EINVAL;
    
    kset_init(kset);
    
    int err = kobject_add(&kset->kobj, NULL, "%s", kobject_name(&kset->kobj));
    if (err) return err;
    
    if (kset_count < MAX_KSETS) {
        kset_list[kset_count++] = kset;
    }
    
    return 0;
}

// 注销kset
void kset_unregister(struct kset *kset) {
    if (!kset) return;
    
    kobject_del(&kset->kobj);
}

// 创建并注册kset
struct kset *kset_create_and_add(const char *name, const struct kset_uevent_ops *uevent_ops,
                                  struct kobject *parent_kobj) {
    struct kset *kset = kcalloc(1, sizeof(*kset), GFP_KERNEL);
    if (!kset) return NULL;
    
    kset->uevent_ops = uevent_ops;
    kobject_set_name(&kset->kobj, name);
    
    if (kset_register(kset)) {
        kfree(kset);
        return NULL;
    }
    
    return kset;
}

// ============================================================================
// sysfs 文件系统支持
// ============================================================================

// sysfs节点类型
enum kernfs_node_type {
    KERNFS_DIR = 0,
    KERNFS_FILE,
    KERNFS_LINK,
};

// sysfs节点
struct kernfs_node {
    atomic_t count;
    atomic_t active;
    struct kernfs_node *parent;
    const char *name;
    struct rb_node rb;
    void *priv;
    enum kernfs_node_type type;
    umode_t mode;
    
    union {
        struct {
            struct list_head children;
            struct rb_root rb_children;
        } dir;
        struct {
            size_t size;
            struct sysfs_ops *ops;
            struct attribute *attr;
        } file;
    };
};

// sysfs根节点
static struct kernfs_node *sysfs_root = NULL;

// 创建sysfs目录
int sysfs_create_dir(struct kobject *kobj) {
    if (!kobj || !kobj->name) return -EINVAL;
    
    struct kernfs_node *parent = kobj->parent ? kobj->parent->sd : sysfs_root;
    if (!parent) return -2;  /* -ENOENT */
    
    struct kernfs_node *kn = kcalloc(1, sizeof(*kn), GFP_KERNEL);
    if (!kn) return -ENOMEM;
    
    atomic_set(&kn->count, 1);
    atomic_set(&kn->active, 0);
    kn->name = strdup(kobj->name);
    kn->parent = parent;
    kn->type = KERNFS_DIR;
    kn->mode = S_IFDIR | 0755;
    INIT_LIST_HEAD(&kn->dir.children);
    kn->dir.rb_children = RB_ROOT;
    kn->priv = kobj;
    
    kobj->sd = kn;
    
    list_add_tail(&kn->rb.rb_node, &parent->dir.children);
    return 0;
}

// 移除sysfs目录
void sysfs_remove_dir(struct kobject *kobj) {
    if (!kobj || !kobj->sd) return;
    
    struct kernfs_node *kn = kobj->sd;
    
    struct kernfs_node *child, *tmp;
    list_for_each_entry_safe(child, tmp, &kn->dir.children, rb.rb_node) {
        list_del(&child->rb.rb_node);
        /* 子目录归某个 kobject 所有时必须同步清 sd：否则先卸父、后卸子时，
           子 kobject 的 kobject_del/sysfs_remove_file 会读写已释放的节点与名字。 */
        if (child->priv) {
            ((struct kobject *)child->priv)->sd = NULL;
        }
        kfree((void *)child->name);
        kfree(child);
    }
    
    list_del(&kn->rb.rb_node);
    kfree((void *)kn->name);
    kfree(kn);
    kobj->sd = NULL;
}

// 创建sysfs文件
int sysfs_create_file(struct kobject *kobj, const struct attribute *attr) {
    if (!kobj || !kobj->sd || !attr) return -EINVAL;
    
    struct kernfs_node *kn = kcalloc(1, sizeof(*kn), GFP_KERNEL);
    if (!kn) return -ENOMEM;
    
    atomic_set(&kn->count, 1);
    kn->name = strdup(attr->name);
    kn->parent = kobj->sd;
    kn->type = KERNFS_FILE;
    kn->mode = attr->mode;
    kn->file.attr = (struct attribute *)attr;
    kn->file.ops = kobj->ktype ? (struct sysfs_ops *)kobj->ktype->sysfs_ops : NULL;
    
    list_add_tail(&kn->rb.rb_node, &kobj->sd->dir.children);
    return 0;
}

// 移除sysfs文件
void sysfs_remove_file(struct kobject *kobj, const struct attribute *attr) {
    if (!kobj || !kobj->sd || !attr) return;
    
    struct kernfs_node *kn;
    list_for_each_entry(kn, &kobj->sd->dir.children, rb.rb_node) {
        if (strcmp(kn->name, attr->name) == 0) {
            list_del(&kn->rb.rb_node);
            kfree((void *)kn->name);
            kfree(kn);
            break;
        }
    }
}

// 创建属性组
int sysfs_create_groups(struct kobject *kobj, const struct attribute_group **groups) {
    if (!kobj || !groups) return -EINVAL;
    
    int i, j;
    for (i = 0; groups[i]; i++) {
        const struct attribute_group *grp = groups[i];
        if (grp->attrs) {
            for (j = 0; grp->attrs[j]; j++) {
                sysfs_create_file(kobj, grp->attrs[j]);
            }
        }
    }
    
    return 0;
}

// 初始化sysfs
int sysfs_init(void) {
    
    sysfs_root = kcalloc(1, sizeof(*sysfs_root), GFP_KERNEL);
    if (!sysfs_root) return -ENOMEM;
    
    atomic_set(&sysfs_root->count, 1);
    sysfs_root->name = strdup("");
    sysfs_root->type = KERNFS_DIR;
    sysfs_root->mode = S_IFDIR | 0755;
    INIT_LIST_HEAD(&sysfs_root->dir.children);
    sysfs_root->dir.rb_children = RB_ROOT;
    
    kernel_kset = kset_create_and_add("kernel", NULL, NULL);
    devices_kset = kset_create_and_add("devices", NULL, NULL);
    drivers_kset = kset_create_and_add("drivers", NULL, NULL);
    module_kset = kset_create_and_add("module", NULL, NULL);
    
    kobject_create_and_add("bus", NULL);
    kobject_create_and_add("class", NULL);
    kobject_create_and_add("dev", NULL);
    kobject_create_and_add("firmware", NULL);
    kobject_create_and_add("fs", NULL);
    kobject_create_and_add("kernel", NULL);
    kobject_create_and_add("power", NULL);
    return 0;
}

// ============================================================================
// uevent 事件通知机制
// ============================================================================

// uevent 动作名表

static const char *kobject_actions[] = {
    [KOBJ_ADD] =     "add",
    [KOBJ_REMOVE] =  "remove",
    [KOBJ_CHANGE] =  "change",
    [KOBJ_MOVE] =    "move",
    [KOBJ_ONLINE] =  "online",
    [KOBJ_OFFLINE] = "offline",
    [KOBJ_BIND] =    "bind",
    [KOBJ_UNBIND] =  "unbind",
};

// uevent监听回调
#define MAX_UEVENT_LISTENERS 16

typedef void (*uevent_listener_t)(const char *action, const char *devpath, 
                                   const char *subsystem, struct kobj_uevent_env *env);

static uevent_listener_t uevent_listeners[MAX_UEVENT_LISTENERS];
static int uevent_listener_count = 0;

// 注册uevent监听
int uevent_register_listener(uevent_listener_t listener) {
    if (uevent_listener_count >= MAX_UEVENT_LISTENERS) return -ENOMEM;
    uevent_listeners[uevent_listener_count++] = listener;
    return 0;
}

// 添加uevent环境变量
int add_uevent_var(struct kobj_uevent_env *env, const char *format, ...) {
    va_list args;
    int len;
    
    if (env->envp_idx >= KOBJ_UEVENT_NUM_ENVP) return -ENOMEM;
    
    va_start(args, format);
    len = vsnprintf(&env->buf[env->buflen], sizeof(env->buf) - env->buflen, 
                    format, args);
    va_end(args);
    
    if (len >= (int)(sizeof(env->buf) - env->buflen)) return -ENOMEM;
    
    env->envp[env->envp_idx++] = &env->buf[env->buflen];
    env->buflen += len + 1;
    
    return 0;
}

// 发送uevent
int kobject_uevent_env(struct kobject *kobj, enum kobject_action action, 
                       struct kobj_uevent_env *env) {
    if (!kobj || action >= ARRAY_SIZE(kobject_actions)) return -EINVAL;
    
    const char *action_str = kobject_actions[action];
    const char *devpath = kobject_name(kobj);
    
    struct kobj_uevent_env local_env;
    if (!env) {
        env = &local_env;
        memset(env, 0, sizeof(*env));
    }
    
    add_uevent_var(env, "ACTION=%s", action_str);
    add_uevent_var(env, "DEVPATH=%s", devpath);
    add_uevent_var(env, "SUBSYSTEM=%s", kobj->kset ? kobject_name(&kobj->kset->kobj) : "unknown");
    add_uevent_var(env, "SEQNUM=%llu", (unsigned long long)atomic_fetch_add(&kobject_count, 1));
    
    if (kobj->kset && kobj->kset->uevent_ops && kobj->kset->uevent_ops->uevent) {
        kobj->kset->uevent_ops->uevent(kobj, env);
    }
    
    for (int i = 0; i < uevent_listener_count; i++) {
        if (uevent_listeners[i]) {
            uevent_listeners[i](action_str, devpath, 
                kobj->kset ? kobject_name(&kobj->kset->kobj) : "unknown", env);
        }
    }
    
    // 记录 uevent 状态位
    if (action == KOBJ_ADD || action == KOBJ_ONLINE || action == KOBJ_BIND) {
        kobj->c_state_uevent_add = 1;
    } else if (action == KOBJ_REMOVE || action == KOBJ_OFFLINE || action == KOBJ_UNBIND) {
        kobj->c_state_uevent_rm = 1;
    }
    
    printk("uevent: %s %s\n", action_str, devpath);
    return 0;
}

// 简化版uevent发送
int kobject_uevent(struct kobject *kobj, enum kobject_action action) {
    return kobject_uevent_env(kobj, action, NULL);
}

// ==================== 设备驱动模型基础 ====================

#define DEVICE_NAME_LEN     64
#define BUS_NAME_LEN        32
#define DRIVER_NAME_LEN     64
#define MAX_DEVICES         1024
#define MAX_DRIVERS         256
#define MAX_BUSES           16
#define MAX_IRQ_VECTORS     256
#define MAX_DMA_CHANNELS    16
#define DEVICE_COUNT_RESOURCE  6

// 设备类型枚举（避开 struct device_type 命名冲突）
enum device_class_type {
    DEVICE_TYPE_NONE = 0,
    DEVICE_TYPE_CHAR,       // 字符设备
    DEVICE_TYPE_BLOCK,      // 块设备
    DEVICE_TYPE_NET,        // 网络设备
    DEVICE_TYPE_PCI,        // PCI设备
    DEVICE_TYPE_USB,        // USB设备
    DEVICE_TYPE_PLATFORM,   // 平台设备
    DEVICE_TYPE_ACPI,       // ACPI设备
    DEVICE_TYPE_I2C,        // I2C设备
    DEVICE_TYPE_SPI,        // SPI设备
    DEVICE_TYPE_MISC,       // 杂项设备
};

// 设备状态
enum device_state {
    DEVICE_STATE_UNINITIALIZED = 0,
    DEVICE_STATE_INITIALIZED,
    DEVICE_STATE_PROBING,
    DEVICE_STATE_ACTIVE,
    DEVICE_STATE_SUSPENDED,
    DEVICE_STATE_OFFLINE,
    DEVICE_STATE_REMOVED,
};

// 电源管理状态
enum pm_state {
    PM_STATE_ON = 0,
    PM_STATE_FREEZE,
    PM_STATE_SUSPEND,
    PM_STATE_HIBERNATE,
    PM_STATE_OFF,
};

// 前向声明
struct device;
struct device_driver;
struct device_type;
struct bus_type;
struct class;
struct irq_desc;
struct dma_chan;
struct usb_device;
struct 平台_设备;

// ==================== 资源管理 ====================

#define IORESOURCE_IO       0x00000100      // IO端口
#define IORESOURCE_MEM      0x00000200      // 内存映射
#define IORESOURCE_IRQ      0x00000400      // 中断线
#define IORESOURCE_DMA      0x00000800      // DMA通道
#define IORESOURCE_BUS      0x00001000      // 总线资源

#define IORESOURCE_PREFETCH 0x00002000      // 可预取
#define IORESOURCE_READONLY 0x00004000      // 只读
#define IORESOURCE_CACHEABLE 0x00008000     // 可缓存
#define IORESOURCE_RANGELENGTH 0x00010000   // 范围长度
#define IORESOURCE_SHADOWABLE 0x00020000    // 可影子

#define IORESOURCE_SIZEALIGN 0x00040000     // 大小对齐
#define IORESOURCE_STARTALIGN 0x00080000    // 起始对齐

#define IORESOURCE_MEM_64   0x00100000      // 64位内存
#define IORESOURCE_WINDOW   0x00200000      // 桥接窗口
#define IORESOURCE_MUXED    0x00400000      // 复用

#define IORESOURCE_EXT_TYPE_BITS 0x01000000 // 扩展类型位
#define IORESOURCE_SYSRAM   0x01000000      // 系统RAM

#define IORESOURCE_IO_16BIT_ADDR 0x00010000 // 16位IO地址

// 资源根节点
struct resource ioport_resource = {
    .name   = "PCI IO",
    .start  = 0,
    .end    = IO_SPACE_LIMIT,
    .flags  = IORESOURCE_IO,
};

struct resource iomem_resource = {
    .name   = "PCI mem",
    .start  = 0,
    .end    = -1,
    .flags  = IORESOURCE_MEM,
};

// ==================== 固件节点句柄 ====================
struct fwnode_handle {
    struct fwnode_handle *secondary;
    const struct fwnode_operations *ops;
    struct device *dev;
    const char *name;
};

// ==================== 设备节点 (Device Tree) ====================
struct device_node {
    const char      *name;
    const char      *type;
    phandle         phandle;
    const char      *full_name;
    const char      *compatible;
    struct fwnode_handle fwnode;

    struct property *properties;
    struct property *deadprops;
    struct device_node *parent;
    struct device_node *child;
    struct device_node *sibling;

    struct kobject kobj;
    unsigned long _flags;
    void *data;
};

// ==================== 属性结构 ====================
struct property {
    char            *name;
    int             length;
    void            *value;
    struct property *next;
};

// ==================== 中断描述符 ====================

struct irq_data {
    u32             mask;
    unsigned int    irq;
    unsigned long   hwirq;
    struct irq_common_data  *common;
    struct irq_chip *chip;
    struct irq_domain *domain;
    void            *chip_data;
};

struct irq_desc {
    struct irq_common_data  irq_common_data;
    struct irq_data         irq_data;
    unsigned int __percpu   *kstat_irqs;
    irq_flow_handler_t      handle_irq;
    struct irqaction        *action;
    unsigned int            status_use_accessors;
    unsigned int            core_internal_state__do_not_mess_with_it;
    unsigned int            depth;
    unsigned int            wake_depth;
    unsigned int            tot_count;
    unsigned int            irq_count;
    unsigned long           last_unhandled;
    unsigned int            irqs_unhandled;
    atomic_t                threads_handled;
    int                     threads_handled_last;
    raw_spinlock_t          lock;
    struct cpumask          *percpu_enabled;
    const struct cpumask    *percpu_affinity;
    const struct cpumask    *affinity_hint;
    struct irq_affinity_notify *affinity_notify;
    struct callback_head    rcu;
    struct kobject          kobj;
    struct mutex            request_mutex;
    int                     parent_irq;
    struct module           *owner;
    const char              *name;
};

struct irq_chip {
    const char      *name;
    unsigned int    (*irq_startup)(struct irq_data *data);
    void            (*irq_shutdown)(struct irq_data *data);
    void            (*irq_enable)(struct irq_data *data);
    void            (*irq_disable)(struct irq_data *data);
    void            (*irq_ack)(struct irq_data *data);
    void            (*irq_mask)(struct irq_data *data);
    void            (*irq_mask_ack)(struct irq_data *data);
    void            (*irq_unmask)(struct irq_data *data);
    void            (*irq_eoi)(struct irq_data *data);
    int             (*irq_set_affinity)(struct irq_data *data, 
                                        const struct cpumask *dest, bool force);
    int             (*irq_retrigger)(struct irq_data *data);
    int             (*irq_set_type)(struct irq_data *data, unsigned int flow_type);
    int             (*irq_set_wake)(struct irq_data *data, unsigned int on);
    void            (*irq_bus_lock)(struct irq_data *data);
    void            (*irq_bus_sync_unlock)(struct irq_data *data);
    void            (*irq_cpu_online)(struct irq_data *data);
    void            (*irq_cpu_offline)(struct irq_data *data);
    void            (*irq_suspend)(struct irq_data *data);
    void            (*irq_resume)(struct irq_data *data);
    void            (*irq_pm_shutdown)(struct irq_data *data);
    int             (*irq_calc_mask)(struct irq_data *data);
    void            (*irq_print_chip)(struct irq_data *data, struct seq_file *p);
    int             (*irq_request_resources)(struct irq_data *data);
    void            (*irq_release_resources)(struct irq_data *data);
    void            (*irq_compose_msi_msg)(struct irq_data *data, struct msi_msg *msg);
    void            (*irq_write_msi_msg)(struct irq_data *data, struct msi_msg *msg);
    int             (*irq_get_irqchip_state)(struct irq_data *data, 
                        enum irqchip_irq_state which, bool *state);
    int             (*irq_set_irqchip_state)(struct irq_data *data,
                        enum irqchip_irq_state which, bool state);
    int             (*irq_set_vcpu_affinity)(struct irq_data *data, void *vcpu_info);
    void            (*ipi_send_single)(struct irq_data *data, unsigned int cpu);
    void            (*ipi_send_mask)(struct irq_data *data, const struct cpumask *dest);
    unsigned long   flags;
};

struct irqaction {
    irq_handler_t       handler;
    void                *dev_id;
    void __percpu       *percpu_dev_id;
    struct irqaction    *next;
    irq_handler_t       thread_fn;
    struct task_struct  *thread;
    struct irqaction    *secondary;
    unsigned int        irq;
    unsigned int        flags;
    unsigned long       thread_flags;
    unsigned long       thread_mask;
    const char          *name;
    struct proc_dir_entry   *dir;
};

// ==================== DMA通道 ====================
struct dma_chan {
    struct dma_device *device;
    void *cookie;
    void *completed_cookie;
    int chan_id;
    struct dma_chan_dev *dev;
    struct list_head device_node;
    struct dma_client *client;
    struct tasklet_struct tasklet;
    void *local;
    int client_count;
    int table_count;
    void *private;
};

struct dma_device {
    struct list_head channels;
    unsigned int chancnt;
    int (*device_alloc_chan_resources)(struct dma_chan *chan);
    void (*device_free_chan_resources)(struct dma_chan *chan);
    struct dma_async_tx_descriptor *(*device_prep_dma_memcpy)(
        struct dma_chan *chan, dma_addr_t dest, dma_addr_t src,
        size_t len, unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_dma_xor)(
        struct dma_chan *chan, dma_addr_t dest, dma_addr_t *src,
        unsigned int src_cnt, size_t len, unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_dma_xor_val)(
        struct dma_chan *chan, dma_addr_t *src, unsigned int src_cnt,
        size_t len, enum sum_check_flags *result, unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_dma_pq)(
        struct dma_chan *chan, dma_addr_t *dst, dma_addr_t *src,
        unsigned int src_cnt, const unsigned char *scf,
        size_t len, unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_dma_pq_val)(
        struct dma_chan *chan, dma_addr_t *pq, dma_addr_t *src,
        unsigned int src_cnt, const unsigned char *scf, size_t len,
        enum sum_check_flags *pqres, unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_dma_interrupt)(
        struct dma_chan *chan, unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_slave_sg)(
        struct dma_chan *chan, struct scatterlist *sgl,
        unsigned int sg_len, enum dma_transfer_direction direction,
        unsigned long flags, void *context);
    struct dma_async_tx_descriptor *(*device_prep_dma_cyclic)(
        struct dma_chan *chan, dma_addr_t buf_addr, size_t buf_len,
        size_t period_len, enum dma_transfer_direction direction,
        unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_interleaved_dma)(
        struct dma_chan *chan, struct dma_interleaved_template *xt,
        unsigned long flags);
    struct dma_async_tx_descriptor *(*device_prep_dma_imm_data)(
        struct dma_chan *chan, dma_addr_t dest, u64 data,
        unsigned long flags);
    int (*device_config)(struct dma_chan *chan,
                         struct dma_slave_config *config);
    int (*device_pause)(struct dma_chan *chan);
    int (*device_resume)(struct dma_chan *chan);
    int (*device_terminate_all)(struct dma_chan *chan);
    void (*device_synchronize)(struct dma_chan *chan);
    enum dma_status (*device_tx_status)(struct dma_chan *chan,
                        dma_cookie_t cookie, struct dma_tx_state *txstate);
    void (*device_issue_pending)(struct dma_chan *chan);
    int (*device_slave_caps)(struct dma_chan *chan,
                             struct dma_slave_caps *caps);
    u32 src_addr_widths;
    u32 dst_addr_widths;
    u32 directions;
    u32 max_burst;
    bool descriptor_reuse;
    enum dma_residue_granularity residue_granularity;
    struct device *dev;
    struct list_head global_node;
    struct tasklet_struct task;
    unsigned int cache_line_size;
    struct kobject *dma_dev;
};

// ==================== 总线类型 ====================

struct bus_type {
    const char      *name;
    const char      *dev_name;
    struct device   *dev_root;
    const struct attribute_group **bus_groups;
    const struct attribute_group **dev_groups;
    const struct attribute_group **drv_groups;
    
    int (*match)(struct device *dev, struct device_driver *drv);
    int (*uevent)(struct device *dev, struct kobj_uevent_env *env);
    int (*probe)(struct device *dev);
    int (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    
    int (*online)(struct device *dev);
    int (*offline)(struct device *dev);
    
    int (*suspend)(struct device *dev, pm_message_t state);
    int (*resume)(struct device *dev);
    
    int (*num_vf)(struct device *dev);
    
    int (*dma_configure)(struct device *dev);
    
    const struct dev_pm_ops *pm;
    
    const struct iommu_ops *iommu_ops;
    
    struct subsys_private *p;
    struct lock_class_key lock_key;
};

// ==================== 设备驱动 ====================

struct device_driver {
    const char      *name;
    struct bus_type *bus;

    struct module   *owner;
    const char      *mod_name;

    bool suppress_bind_attrs;

    enum probe_type probe_type;

    const struct of_device_id *of_match_table;
    const struct acpi_device_id *acpi_match_table;

    const struct device_id *id_table;
    const char      *desc;

    int (*probe)(struct device *dev);
    int (*remove)(struct device *dev);
    void (*shutdown)(struct device *dev);
    int (*suspend)(struct device *dev, pm_message_t state);
    int (*resume)(struct device *dev);

    const struct attribute_group **groups;

    const struct dev_pm_ops *pm;
    void (*coredump)(struct device *dev);

    struct driver_private *p;
};

// ==================== 设备 ====================

struct device {
    struct device       *parent;
    struct device_private   *p;

    struct kobject      kobj;
    char                init_name[64];
    const struct device_type *type;
    struct mutex        mutex;

    enum device_state   state;

    struct bus_type     *bus;
    struct device_driver *driver;
    void                *平台_数据;
    void                *driver_data;
    struct dev_pm_info  power;
    struct dev_pm_domain    *pm_domain;

    struct dev_msi_info msi;
    struct dev_pin_info *pins;

    struct dma_map_ops  *dma_ops;
    u64                 *dma_mask;
    u64                 coherent_dma_mask;
    u64                 bus_dma_limit;
    const struct bus_dma_region *dma_range_map;

    struct device_dma_parameters *dma_parms;

    struct list_head    dma_pools;

    struct dma_coherent_mem *dma_mem;

    struct cma *cma_area;
    struct cma *cma_area_default;

    struct dev_archdata archdata;
    struct device_node  *of_node;
    struct fwnode_handle    *fwnode;
    const void          *of_match;
    const void          *acpi_match;

    dev_t               devt;
    u32                 id;
    spinlock_t          devres_lock;
    struct list_head    devres_head;

    struct class        *class;
    const struct attribute_group **groups;
    void    (*release)(struct device *dev);

    struct iommu_group  *iommu_group;
    struct iommu_fwspec *iommu_fwspec;

    struct dev_iommu    *iommu;

    bool                offline_disabled:1;
    bool                offline:1;
    bool                of_node_reused:1;
    bool                state_synced:1;
    bool                can_match:1;
};

// ==================== 设备类型 ====================
struct device_type {
    const char *name;
    const struct attribute_group **groups;
    int (*uevent)(struct device *dev, struct kobj_uevent_env *env);
    char *(*devnode)(struct device *dev, umode_t *mode,
                     kuid_t *uid, kgid_t *gid);
    void (*release)(struct device *dev);
    int (*init_name)(struct device *dev);
};

// class_private (类私有数据)
struct class_private {
    struct kset *class_dirs;
    struct list_head class_devices;
    struct kobject class_kobj;
};

// ==================== 类 ====================
struct class {
    const char      *name;
    struct module   *owner;
    
    const struct attribute_group **class_groups;
    const struct attribute_group **dev_groups;
    struct kobject          *dev_kobj;
    
    int (*dev_uevent)(struct device *dev, struct kobj_uevent_env *env);
    char *(*devnode)(struct device *dev, umode_t *mode);
    void (*class_release)(struct class *class);
    void (*dev_release)(struct device *dev);
    
    int (*suspend)(struct device *dev, pm_message_t state);
    int (*resume)(struct device *dev);
    
    const struct kobj_ns_type_operations *ns_type;
    const void *(*namespace)(struct device *dev);
    
    const struct dev_pm_ops *pm;
    
    struct subsys_private *p;
};

// ==================== PCI设备 ====================

#define PCI_MAX_BAR         6
#define PCI_ROM_RESOURCE    6

struct pci_dev {
    struct list_head bus_list;
    struct pci_bus  *bus;
    struct pci_bus  *subordinate;
    
    void            *sysdata;
    struct proc_dir_entry *procent;
    struct pci_slot *slot;
    
    unsigned int    devfn;
    unsigned short  vendor;
    unsigned short  device;
    unsigned short  subsystem_vendor;
    unsigned short  subsystem_device;
    unsigned int    class;
    u8              revision;
    u8              hdr_type;
    u32             devcap;
    u8              pcie_cap;
    u8              msi_cap;
    u8              msix_cap;
    u8              pcie_mpss:3;
    u8              rom_base_reg;
    u8              pin;
    u16             pcie_flags_reg;
    
    struct pci_driver *driver;
    u64             dma_mask;
    struct device   dev;
    
    int             cfg_size;
    unsigned int    irq;
    
    struct resource resource[DEVICE_COUNT_RESOURCE];
    struct resource dma_resource[DEVICE_COUNT_RESOURCE];
    struct resource io_resource[DEVICE_COUNT_RESOURCE];
    
    char            name[DEVICE_NAME_LEN];
    char            pretty_name[DEVICE_NAME_LEN];
    
    int             (*enable)(struct pci_dev *dev);
    void            (*disable)(struct pci_dev *dev);
    int             (*set_dma_mask)(struct pci_dev *dev, u64 mask);
    int             (*set_consistent_dma_mask)(struct pci_dev *dev, u64 mask);
    int             (*set_pcie_reset_state)(struct pci_dev *dev,
                        enum pcie_reset_state state);
    int             (*set_pcie_thunderbolt)(struct pci_dev *dev, bool enable);
    int             (*reset_subordinate)(struct pci_dev *dev);
    int             (*wait_for_pending_transaction)(struct pci_dev *dev);
    int             (*reset_prepare)(struct pci_dev *dev);
    void            (*reset_done)(struct pci_dev *dev);
    int             (*shutdown)(struct pci_dev *dev);
    
    unsigned int    is_physfn:1;
    unsigned int    is_virtfn:1;
    unsigned int    reset_fn:1;
    unsigned int    is_hotplug_bridge:1;
    unsigned int    is_bridge:1;
    unsigned int    no_vf_scan:1;
    unsigned int    no_command_memory:1;
    
    struct pci_vpd  *vpd;
    
    struct pci_sriov *sriov;
    struct pci_ats  *ats;
    struct pci_pasid *pasid;
    
    phys_addr_t     rom;
    size_t          romlen;
    
    char            *driver_override;
};

// pci_bus 见上
// pci_ops
struct pci_ops {
    int (*read)(struct pci_bus *bus, unsigned int devfn, int where,
                int size, u32 *val);
    int (*write)(struct pci_bus *bus, unsigned int devfn, int where,
                 int size, u32 val);
};

// pci_channel_state（须先于 pci_error_handlers）
enum pci_channel_state {
    pci_channel_io_normal,
    pci_channel_io_frozen,
    pci_channel_io_perm_failure,
};

// pci_error_handlers
struct pci_error_handlers {
    void (*error_detected)(struct pci_dev *dev, enum pci_channel_state state);
    void (*slot_reset)(struct pci_dev *dev);
    void (*resume)(struct pci_dev *dev);
};

// pci_dynids
struct pci_dynids {
    struct list_head list;
    spinlock_t lock;
};

// pci_driver
struct pci_driver {
    struct list_head node;
    const char      *name;
    const struct pci_device_id *id_table;
    int (*probe)(struct pci_dev *dev, const struct pci_device_id *id);
    void (*remove)(struct pci_dev *dev);
    int (*suspend)(struct pci_dev *dev, pm_message_t state);
    int (*resume)(struct pci_dev *dev);
    void (*shutdown)(struct pci_dev *dev);
    struct device_driver    driver;
    struct pci_dynids       dynids;
};

// ==================== USB设备 ====================

// usb_tt
struct usb_tt {
    struct usb_device *usb_dev;
    int multi;
};

// usb_bus
struct usb_bus {
    struct device *controller;
    int busnum;
    struct usb_device *root_hub;
};

// usb_endpoint_descriptor（须先于 usb_host_endpoint）
struct usb_endpoint_descriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bEndpointAddress;
    uint8_t bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t bInterval;
};

// usb_host_endpoint
struct usb_host_endpoint {
    struct usb_endpoint_descriptor desc;
    unsigned char *extra;
    int extralen;
};

// usb_config_descriptor（须先于 usb_host_config）
struct usb_config_descriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumInterfaces;
    uint8_t bConfigurationValue;
    uint8_t iConfiguration;
    uint8_t bmAttributes;
    uint8_t bMaxPower;
};

// usb_host_config
struct usb_host_config {
    struct usb_config_descriptor desc;
    unsigned char *extra;
    int extralen;
};

// usb_bos_descriptor（须先于 usb_host_bos）
struct usb_bos_descriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumDeviceCaps;
};

// usb_ext_cap_descriptor
struct usb_ext_cap_descriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bDevCapabilityType;
    uint32_t bmAttributes;
};

// usb_ss_cap_descriptor
struct usb_ss_cap_descriptor {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bDevCapabilityType;
    uint8_t bmAttributes;
    uint16_t wSpeedsSupported;
    uint8_t bFunctionalitySupport;
    uint8_t bU1DevExitLat;
    uint16_t wU2DevExitLat;
};

// usb_host_bos
struct usb_host_bos {
    struct usb_bos_descriptor desc;
    struct usb_ext_cap_descriptor *ext_cap;
    struct usb_ss_cap_descriptor *ss_cap;
};

// usb_device_state
enum usb_device_state {
    USB_STATE_NOTATTACHED,
    USB_STATE_ATTACHED,
    USB_STATE_POWERED,
    USB_STATE_RECONNECTING,
    USB_STATE_UNAUTHENTICATED,
    USB_STATE_DEFAULT,
    USB_STATE_ADDRESS,
    USB_STATE_CONFIGURED,
    USB_STATE_SUSPENDED,
};

// usb_device_speed
enum usb_device_speed {
    USB_SPEED_UNKNOWN,
    USB_SPEED_LOW,
    USB_SPEED_FULL,
    USB_SPEED_HIGH,
    USB_SPEED_WIRELESS,
    USB_SPEED_SUPER,
    USB_SPEED_SUPER_PLUS,
};

// wusb_dev
struct wusb_dev {
    int dummy;
};

// usb_device_removable
enum usb_device_removable {
    USB_DEVICE_REMOVABLE_UNKNOWN,
    USB_DEVICE_REMOVABLE,
    USB_DEVICE_FIXED,
};

// usb2_lpm_parameters
struct usb2_lpm_parameters {
    unsigned int besl;
    unsigned int timeout;
};

// usb3_lpm_parameters
struct usb3_lpm_parameters {
    unsigned int u1_pel;
    unsigned int u2_pel;
};

// usb_device (简化版)
struct usb_device {
    int devnum;
    char devpath[16];
    enum usb_device_state state;
    enum usb_device_speed speed;
    struct usb_tt *tt;
    int ttport;
    struct usb_device *parent;
    struct usb_bus *bus;
    struct usb_host_endpoint ep0;
    struct device dev;
    struct usb_device_descriptor descriptor;
    struct usb_host_config *actconfig;
    struct usb_host_endpoint *ep_in[16];
    struct usb_host_endpoint *ep_out[16];
    char **rawdescriptors;
    unsigned short bus_mA;
    u8 portnum;
    u8 level;
    u8 devaddr;
    unsigned can_submit:1;
    unsigned authorized:1;
    unsigned string_langid;
    char *product;
    char *manufacturer;
    char *serial;
    struct list_head filelist;
    int maxchild;
    struct usb_device **children;
    u32 quirks;
    struct wusb_dev *wusb_dev;
    int slot_id;
    enum usb_device_removable removable;
    struct usb2_lpm_parameters l1_params;
    struct usb3_lpm_parameters u1_params;
    struct usb3_lpm_parameters u2_params;
};

// usb_dynids
struct usb_dynids {
    struct list_head list;
    spinlock_t lock;
};

// usbdrv_wrap
struct usbdrv_wrap {
    struct device_driver driver;
};

// usb_driver
struct usb_driver {
    const char *name;
    int (*probe)(struct usb_interface *intf, const struct usb_device_id *id);
    void (*disconnect)(struct usb_interface *intf);
    int (*suspend)(struct usb_interface *intf, pm_message_t message);
    int (*resume)(struct usb_interface *intf);
    const struct usb_device_id *id_table;
    struct usb_dynids dynids;
    struct usbdrv_wrap drvwrap;
    unsigned int no_dynamic_id:1;
    unsigned int supports_autosuspend:1;
};

// ==================== 平台设备 ====================

// PLATFORM_NAME_LEN
#ifndef PLATFORM_NAME_SIZE
#define PLATFORM_NAME_SIZE  20
#endif

// DISK_NAME_LEN
#ifndef DISK_NAME_LEN
#define DISK_NAME_LEN  32
#endif

struct 平台_设备 {
    const char *name;
    int id;
    struct device dev;
    u32 num_resources;
    struct resource *resource;
    const struct 平台_设备号 *id_entry;
    const char *driver_override;
};

struct 平台_驱动 {
    int (*probe)(struct 平台_设备 *);
    int (*remove)(struct 平台_设备 *);
    void (*shutdown)(struct 平台_设备 *);
    int (*suspend)(struct 平台_设备 *, pm_message_t state);
    int (*resume)(struct 平台_设备 *);
    struct device_driver driver;
    const struct 平台_设备号 *id_table;
    bool prevent_deferred_probe;
};

// ==================== 字符设备（cdev 见上） ====================

// ==================== 块设备（定义见上） ====================

// xarray (简化)
struct xarray {
    unsigned long *xa;
};

// ==================== 网络设备 ====================

struct net_device {
    char            name[IFNAMSIZ];
    struct hlist_node name_hlist;
    struct dev_ifalias *ifalias;
    unsigned char   name_assign_type;
    
    unsigned long           mem_end;
    unsigned long           mem_start;
    unsigned long           base_addr;
    int                     irq;
    
    unsigned long           state;
    
    struct list_head        dev_list;
    struct list_head        napi_list;
    struct list_head        unreg_list;
    struct list_head        close_list;
    struct list_head        ptype_all;
    struct list_head        ptype_specific;
    
    struct {
        struct list_head upper;
        struct list_head lower;
    } adj_list;
    
    netdev_features_t       features;
    netdev_features_t       hw_features;
    netdev_features_t       wanted_features;
    netdev_features_t       vlan_features;
    netdev_features_t       hw_enc_features;
    netdev_features_t       mpls_features;
    netdev_features_t       gso_partial_features;
    
    int                     ifindex;
    u16                     gflags;
    
    unsigned int            mtu;
    unsigned int            min_mtu;
    unsigned int            max_mtu;
    unsigned short          type;
    unsigned short          hard_header_len;
    unsigned char           min_header_len;
    
    unsigned short          needed_headroom;
    unsigned short          needed_tailroom;
    
    unsigned char           perm_addr[MAX_ADDR_LEN];
    unsigned char           addr_assign_type;
    unsigned char           addr_conf;
    unsigned char           current_dev_addr[MAX_ADDR_LEN];
    
    struct kobject          *dev_addr_kobj;
    
    unsigned char           broadcast[MAX_ADDR_LEN];
    
    struct netdev_rx_queue  *_rx;
    unsigned int            num_rx_queues;
    unsigned int            real_num_rx_queues;
    
    struct bpf_prog __rcu   *xdp_prog;
    unsigned long           gro_flush_timeout;
    int                     napi_defer_hard_irqs;
    unsigned int            gro_max_size;
    
    struct netdev_queue     *_tx;
    unsigned int            num_tx_queues;
    unsigned int            real_num_tx_queues;
    struct Qdisc            *qdisc;
    unsigned int            tx_queue_len;
    spinlock_t              tx_global_lock;
    
    struct xdp_dev_bulk_queue *xdp_bulkq;
    
    struct timer_list       watchdog_timer;
    int                     watchdog_timeo;
    
    u32                     proto_down_reason;
    
    struct list_head        todo_list;
    
    struct list_head        link_watch_list;
    
    enum { NETREG_UNINITIALIZED=0,
           NETREG_REGISTERED,
           NETREG_UNREGISTERING,
           NETREG_UNREGISTERED,
           NETREG_RELEASED,
           NETREG_DUMMY,
    } reg_state:8;
    
    bool dismantle;
    
    enum {
        RTNL_LINK_INITIALIZED,
        RTNL_LINK_INITIALIZING,
    } rtnl_link_state:16;
    
    bool needs_free_netdev;
    void (*priv_destructor)(struct net_device *dev);
    
    struct net_device_stats stats;
    struct net_device_core_stats __percpu *core_stats;
    
    struct iw_handler_def   *wireless_handlers;
    struct iw_public_data   *wireless_data;
    
    const struct net_device_ops *netdev_ops;
    const struct ethtool_ops *ethtool_ops;
    
    const struct forwarding_accel_ops *fwd_ops;
    
    const struct header_ops *header_ops;
    
    unsigned char           operstate;
    unsigned char           link_mode;
    
    unsigned char           if_port;
    unsigned char           dma;
    
    unsigned int            flags;
    unsigned long long      priv_flags;
    
    spinlock_t              addr_list_lock;
    int                     promiscuity;
    int                     allmulti;
    
    struct in_device __rcu  *ip_ptr;
    struct dn_dev __rcu     *dn_ptr;
    struct inet6_dev __rcu  *ip6_ptr;
    struct net_device_ops_extended *extended;
    const struct ndisc_ops *ndisc_ops;
    
    void                    *ax25_ptr;
    struct wireless_dev     *ieee80211_ptr;
    struct wpan_dev         *ieee802154_ptr;
    struct mpls_dev __rcu   *mpls_ptr;
    
    struct dst_ops          *dst_ops;
    struct devnet_queue     *rx_queue;
    
    struct netdev_queue __rcu *ingress_queue;
    
    unsigned char           dev_id;
    unsigned char           dev_port;
    
    unsigned char           numa_node;
    bool                    _rx_page_pool_alloc_failed;
    
    struct napi_struct      *napi;
    struct list_head        napi_hash;
    int                     napi_id;
    
    struct bpf_prog __rcu   *tcx_ingress_prog;
    struct bpf_prog __rcu   *tcx_egress_prog;
    struct bpf_mprog_entry __rcu *tcx_ingress;
    struct bpf_mprog_entry __rcu *tcx_egress;
    
    struct xdp_metadata_ops *xdp_metadata_ops;
    struct xsk_buff_pool    *xsk_pool;
    
    struct device           dev;
    const struct attribute_group *sysfs_groups[4];
    const struct attribute_group *sysfs_rx_queue_group;
    
    const struct rtnl_link_ops *rtnl_link_ops;
    
    const struct dcbnl_rtnl_ops *dcbnl_ops;
    
    unsigned int            gso_max_size;
    u16                     gso_max_segs;
    
    unsigned int            gso_ipv4_max_size;
    
    struct list_head        net_notifier_list;
    
    const struct udp_tunnel_nic_info *udp_tunnel_nic_info;
    struct udp_tunnel_nic   *udp_tunnel_nic;
    
    struct bpf_prog __rcu   *xdp_state[__XDP_MODE_MAX];
    
    u8                      xdp_zc_max_segs;
    
    struct devlink_port     *devlink_port;
    
    unsigned int            fcoe_ddp_xid;
    
    struct napi_struct      *rx_napi;
    struct napi_struct      *tx_napi;
    
    struct list_head        upper_dev_list;
    
    struct hlist_head       *xdp_rxq;
    rx_handler_func_t __rcu *rx_handler;
    void __rcu              *rx_handler_data;
    
    struct mini_Qdisc __rcu *miniq_ingress;
    struct mini_Qdisc __rcu *miniq_egress;
    
    struct netdev_queue __rcu *rx_cpu_rmap;
    
    struct hlist_node       index_hlist;
    
    struct netdev_queue     *real_num_tx_queues_used;
    
    struct net_device_stats __percpu *stats_offload;
    
    struct net              *nd_net;
    
    void                    *ml_priv;
    
    union {
        struct pcpu_lstats __percpu *lstats;
        struct pcpu_sw_netstats __percpu *tstats;
        struct pcpu_dstats __percpu *dstats;
    };
    
    struct garp_port __rcu  *garp_port;
    struct mrp_port __rcu   *mrp_port;
    
    struct device           *dev_parent;
    
    struct phy_device       *phydev;
    struct sfp_bus          *sfp_bus;
    
    struct lock_class_key   *qdisc_tx_busylock;
    struct lock_class_key   *qdisc_running_key;
    bool                    proto_down;
    unsigned int            wol_enabled:1;
    unsigned int            threaded:1;
};

// ==================== 网络设备操作表 ====================
struct net_device_ops {
    int (*ndo_init)(struct net_device *dev);
    void (*ndo_uninit)(struct net_device *dev);
    int (*ndo_open)(struct net_device *dev);
    int (*ndo_stop)(struct net_device *dev);
    netdev_tx_t (*ndo_start_xmit)(struct sk_buff *skb,
                                  struct net_device *dev);
    netdev_features_t (*ndo_features_check)(struct sk_buff *skb,
            struct net_device *dev, netdev_features_t features);
    u16 (*ndo_select_queue)(struct net_device *dev, struct sk_buff *skb,
                            struct net_device *sb_dev);
    void (*ndo_change_rx_flags)(struct net_device *dev, int flags);
    void (*ndo_set_rx_mode)(struct net_device *dev);
    int (*ndo_set_mac_address)(struct net_device *dev, void *addr);
    int (*ndo_validate_addr)(struct net_device *dev);
    int (*ndo_do_ioctl)(struct net_device *dev, struct ifreq *ifr, int cmd);
    int (*ndo_set_config)(struct net_device *dev, struct ifmap *map);
    int (*ndo_change_mtu)(struct net_device *dev, int new_mtu);
    int (*ndo_neigh_setup)(struct net_device *dev,
                           struct neigh_parms *);
    void (*ndo_tx_timeout)(struct net_device *dev, unsigned int txqueue);
    void (*ndo_get_stats64)(struct net_device *dev,
                            struct rtnl_link_stats64 *storage);
    bool (*ndo_has_offload_stats)(const struct net_device *dev, int attr_id);
    int (*ndo_get_offload_stats)(int attr_id, const struct net_device *dev,
                                 void *attr_data);
    struct net_device_stats *(*ndo_get_stats)(struct net_device *dev);
    int (*ndo_vlan_rx_add_vid)(struct net_device *dev, __be16 proto, u16 vid);
    int (*ndo_vlan_rx_kill_vid)(struct net_device *dev, __be16 proto, u16 vid);
    int (*ndo_poll_controller)(struct net_device *dev);
    int (*ndo_netpoll_setup)(struct net_device *dev, struct netpoll_info *info);
    void (*ndo_netpoll_cleanup)(struct net_device *dev);
    int (*ndo_set_vf_mac)(struct net_device *dev, int queue, u8 *mac);
    int (*ndo_set_vf_vlan)(struct net_device *dev, int queue, u16 vlan,
                           u8 qos, __be16 proto);
    int (*ndo_set_vf_rate)(struct net_device *dev, int vf, int min_tx_rate,
                           int max_tx_rate);
    int (*ndo_set_vf_spoofchk)(struct net_device *dev, int vf, bool setting);
    int (*ndo_set_vf_trust)(struct net_device *dev, int vf, bool setting);
    int (*ndo_get_vf_config)(struct net_device *dev, int vf,
                             struct ifla_vf_info *ivf);
    int (*ndo_set_vf_link_state)(struct net_device *dev, int vf, int link_state);
    int (*ndo_get_vf_stats)(struct net_device *dev, int vf,
                            struct ifla_vf_stats *vf_stats);
    int (*ndo_set_vf_port)(struct net_device *dev, int vf,
                           struct nlattr *port[]);
    int (*ndo_get_vf_port)(struct net_device *dev, int vf, struct sk_buff *skb);
    int (*ndo_set_vf_guid)(struct net_device *dev, int vf, u64 guid,
                           int guid_type);
    int (*ndo_setup_tc)(struct net_device *dev, enum tc_setup_type type,
                        void *type_data);
    int (*ndo_add_slave)(struct net_device *dev, struct net_device *slave_dev,
                         struct netlink_ext_ack *extack);
    int (*ndo_del_slave)(struct net_device *dev, struct net_device *slave_dev);
    struct net_device *(*ndo_get_xmit_slave)(struct net_device *dev,
            struct sk_buff *skb, bool all_slaves);
    struct net_device *(*ndo_sk_get_lower_dev)(struct net_device *dev,
            struct sock *sk);
    int (*ndo_get_lock_subclass)(struct net_device *dev);
    int (*ndo_set_tx_maxrate)(struct net_device *dev, int queue_index,
                              u32 maxrate);
    int (*ndo_get_iflink)(const struct net_device *dev);
    int (*ndo_change_proto_down)(struct net_device *dev, bool proto_down);
    int (*ndo_fill_metadata_dst)(struct net_device *dev, struct sk_buff *skb);
    void (*ndo_set_rx_headroom)(struct net_device *dev, int needed_headroom);
    int (*ndo_bpf)(struct net_device *dev, struct netdev_bpf *bpf);
    int (*ndo_xdp_xmit)(struct net_device *dev, int n,
                        struct xdp_frame **frames, u32 flags);
    struct net_device *(*ndo_xdp_get_xmit_slave)(struct net_device *dev,
            struct xdp_buff *xdp);
    int (*ndo_xsk_wakeup)(struct net_device *dev, u32 queue_id, u32 flags);
    int (*ndo_tunnel_ctl)(struct net_device *dev, struct ip_tunnel_parm *p,
                          int cmd);
    int (*ndo_get_phys_port_name)(struct net_device *dev,
                                  char *name, size_t len);
    int (*ndo_get_port_parent_id)(struct net_device *dev,
                                  struct netdev_phys_item_id *ppid);
    int (*ndo_get_devlink_port)(struct net_device *dev,
                                struct devlink_port **port);
    int (*ndo_get_peer_dev)(struct net_device *dev,
                            struct net_device **peer_dev);
};

// ==================== 驱动核心API ====================

// 设备注册/注销
int device_register(struct device *dev);
void device_unregister(struct device *dev);
int device_add(struct device *dev);
void device_del(struct device *dev);
void device_initialize(struct device *dev);

// 驱动注册/注销
int driver_register(struct device_driver *drv);
void driver_unregister(struct device_driver *drv);

// 总线注册/注销
int bus_register(struct bus_type *bus);
void bus_unregister(struct bus_type *bus);

// 内存IO辅助函数
void __iomem *ioremap(resource_size_t offset, unsigned long size);
void iounmap(void __iomem *addr);

/* ioremap 专用窗口：0xFFFF8500… 起 64MB，避开驱动固定窗口
   0xFFFF8000~8400… 与 内存探测 的 HIGHMEM 0xFFFFC000…。4KB 粒度，失败回滚。 */
#define IOREMAP_BASE   0xFFFF850000000000ULL
#define IOREMAP_LIMIT  (IOREMAP_BASE + 0x4000000ULL)
#define IOREMAP_SLOTS  32

struct ioremap_region {
    uint64_t virt;
    uint64_t size;
    bool     used;
};
static struct ioremap_region g_ioremap_regions[IOREMAP_SLOTS];
static uint64_t g_ioremap_next;
static spinlock_t g_ioremap_lock;

void __iomem *ioremap(resource_size_t offset, unsigned long size) {
    if (size == 0) size = 1;
    uint64_t span = ((uint64_t)size + 0xFFFULL) & ~0xFFFULL;
    uint64_t phys = (uint64_t)offset & ~0xFFFULL;

    spin_lock(&g_ioremap_lock);
    if (g_ioremap_next == 0) g_ioremap_next = IOREMAP_BASE;
    int slot = -1;
    for (int i = 0; i < IOREMAP_SLOTS; i++)
        if (!g_ioremap_regions[i].used) { slot = i; break; }
    uint64_t virt = g_ioremap_next;
    if (slot < 0 || virt + span > IOREMAP_LIMIT) {
        spin_unlock(&g_ioremap_lock);
        printk("ioremap: 失败 phys=%lx size=%lx（窗口或槽位耗尽）\n",
               (unsigned long)offset, size);
        return NULL;
    }
    uint64_t done = 0;
    for (; done < span; done += 0x1000) {
        if (map_page_4k(virt + done, phys + done) != 0) {
            while (done > 0) {
                done -= 0x1000;
                unmap_page_4k(virt + done);
            }
            spin_unlock(&g_ioremap_lock);
            printk("ioremap: 页表映射失败 phys=%lx size=%lx\n",
                   (unsigned long)offset, size);
            return NULL;
        }
    }
    g_ioremap_regions[slot].virt = virt;
    g_ioremap_regions[slot].size = span;
    g_ioremap_regions[slot].used = true;
    g_ioremap_next = virt + span;
    spin_unlock(&g_ioremap_lock);
    return (void __iomem *)(uintptr_t)virt;
}

void iounmap(void __iomem *addr) {
    if (!addr) return;
    uint64_t v = (uint64_t)(uintptr_t)addr;
    spin_lock(&g_ioremap_lock);
    for (int i = 0; i < IOREMAP_SLOTS; i++) {
        if (!g_ioremap_regions[i].used || g_ioremap_regions[i].virt != v) continue;
        uint64_t span = g_ioremap_regions[i].size;
        g_ioremap_regions[i].used = false;
        if (v + span == g_ioremap_next) g_ioremap_next = v;   /* 只回收栈顶 */
        spin_unlock(&g_ioremap_lock);
        for (uint64_t off = 0; off < span; off += 0x1000)
            unmap_page_4k(v + off);
        return;
    }
    spin_unlock(&g_ioremap_lock);
}

static inline struct resource *request_mem_region(resource_size_t start, resource_size_t n, const char *name) {
    (void)start; (void)n; (void)name; return NULL;
}
static inline void release_mem_region(resource_size_t start, resource_size_t n) {
    (void)start; (void)n;
}
static inline resource_size_t resource_size(const struct resource *res) {
    return res->end - res->start + 1;
}

// PCI驱动API
int pci_register_driver(struct pci_driver *drv);
void pci_unregister_driver(struct pci_driver *drv);
int pci_enable_device(struct pci_dev *dev);
void pci_disable_device(struct pci_dev *dev);
void __iomem *pci_iomap(struct pci_dev *dev, int bar, unsigned long maxlen);
void pci_iounmap(struct pci_dev *dev, void __iomem *addr);
int pci_request_regions(struct pci_dev *dev, const char *res_name);
void pci_release_regions(struct pci_dev *dev);
int pci_set_dma_mask(struct pci_dev *dev, u64 mask);
int pci_set_consistent_dma_mask(struct pci_dev *dev, u64 mask);

// USB驱动API
int usb_register_driver(struct usb_driver *drv, struct module *owner,
                        const char *mod_name);
void usb_deregister_driver(struct usb_driver *drv);
struct usb_interface *usb_get_intf(struct usb_interface *intf);
void usb_put_intf(struct usb_interface *intf);
struct usb_device *usb_get_dev(struct usb_device *dev);
void usb_put_dev(struct usb_device *dev);
int usb_submit_urb(struct urb *urb, gfp_t mem_flags);
int usb_control_msg(struct usb_device *dev, unsigned int pipe, __u8 request,
                    __u8 requesttype, __u16 value, __u16 index, void *data,
                    __u16 size, int timeout);
int usb_bulk_msg(struct usb_device *usb_dev, unsigned int pipe, void *data,
                 int len, int *actual_length, int timeout);

// 平台驱动API
int 平台_驱动注册(struct 平台_驱动 *drv);
void 平台_驱动注销(struct 平台_驱动 *drv);
int 平台_设备注册(struct 平台_设备 *pdev);
void 平台_设备注销(struct 平台_设备 *pdev);
struct resource *平台_取资源(struct 平台_设备 *dev,
                                       unsigned int type, unsigned int num);
int 平台_取中断号(struct 平台_设备 *dev, unsigned int num);

// 字符设备API
int register_chrdev(unsigned int major, const char *name,
                    const struct file_operations *fops);
void unregister_chrdev(unsigned int major, const char *name);
int cdev_add(struct cdev *p, dev_t dev, unsigned int count);
void cdev_del(struct cdev *p);
void cdev_init(struct cdev *cdev, const struct file_operations *fops);

// 块设备API
struct gendisk *alloc_disk(int minors);
void del_gendisk(struct gendisk *gp);
void add_disk(struct gendisk *disk);
void set_device_ro(struct block_device *bdev, int flag);
void blk_queue_logical_block_size(struct request_queue *q, unsigned short size);
void blk_queue_max_hw_sectors(struct request_queue *q, unsigned int max_hw_sectors);

// 网络设备API
void register_netdev(struct net_device *dev);
void unregister_netdev(struct net_device *dev);
struct net_device *alloc_netdev(int sizeof_priv, const char *name,
                                unsigned char name_assign_type,
                                void (*setup)(struct net_device *));
void free_netdev(struct net_device *dev);
void netif_start_queue(struct net_device *dev);
void netif_stop_queue(struct net_device *dev);
void netif_wake_queue(struct net_device *dev);
void netif_receive_skb(struct sk_buff *skb);
int netif_rx(struct sk_buff *skb);

// 中断API
int request_irq(unsigned int irq, irq_handler_t handler, unsigned long flags,
                const char *name, void *dev);
void free_irq(unsigned int irq, void *dev);
/* 签名须与 中断控制与架构.c 定义一致（void）；跨 TU 原型冲突在 C 标准中不可接受。 */
void enable_irq(unsigned int irq);
void disable_irq(unsigned int irq);
void disable_irq_nosync(unsigned int irq);

// DMA API
void dma_release_channel(struct dma_chan *chan);
int dmaengine_submit(struct dma_async_tx_descriptor *desc);
void dma_async_issue_pending(struct dma_chan *chan);
struct dma_async_tx_descriptor *dmaengine_prep_slave_single(
    struct dma_chan *chan, dma_addr_t buf, size_t len,
    enum dma_transfer_direction dir, unsigned long flags);

// ==================== 驱动核心实现 ====================

static struct list_head device_list = LIST_HEAD_INIT(device_list);
static struct list_head driver_list = LIST_HEAD_INIT(driver_list);
static struct list_head bus_list = LIST_HEAD_INIT(bus_list);
static atomic_t device_count = ATOMIC_INIT(0);
static atomic_t driver_count = ATOMIC_INIT(0);

/* PCI 驱动注册与匹配：以枚举结果为准构造 pci_dev 交给 probe。
   原空桩返回 0 会静默失效（驱动未入总线、probe 不执行），必须真实实现。
   probe 返回非 0 表示驱动不了该设备：解绑并继续尝试其它驱动。 */

#ifndef PCI_ANY_ID
#define PCI_ANY_ID (~0U)
#endif
#define PCI_DRIVER_MAX_SLOTS 32      /* 驱动数上限 */
#define PCI_BOUND_MAX        128     /* 已绑定槽位上限 */

/* id_table 项匹配：各 ID 字段相等或为 PCI_ANY_ID；类码按掩码比较。
   u32 与 u16 比较前先提升。 */
static int pci_id_match(const struct pci_device_id *id, const struct pci_device *d)
{
    if (id->vendor  != PCI_ANY_ID && id->vendor  != (uint32_t)d->vendor_id)  return 0;
    if (id->device  != PCI_ANY_ID && id->device  != (uint32_t)d->device_id)  return 0;
    if (id->subvendor != PCI_ANY_ID || id->subdevice != PCI_ANY_ID) {
        /* 子系统 ID 未采集：声明该约束的项一律不匹配，不能当通配（否则会绑错设备）。 */
        return 0;
    }
    if (id->class_mask != 0) {
        uint32_t dev_class = ((uint32_t)d->class_code << 16) |
                             ((uint32_t)d->subclass  << 8)  |
                             (uint32_t)d->prog_if;
        if ((dev_class & id->class_mask) != (id->class_val & id->class_mask))
            return 0;
    }
    return 1;
}

/* 取内存型 BAR 物理基址：bit0=1 为 I/O，type=0x2 为 64 位（拼相邻 BAR）。0=无。 */
static uint64_t pci_bar_mem_base(const struct pci_device *d, int bar)
{
    if (bar < 0 || bar > 5) return 0;
    uint32_t v = d->bar[bar];
    if (v & 0x1) return 0;                       /* I/O 空间 BAR，跳过 */
    uint32_t type = (v >> 1) & 0x3;
    uint64_t base = (uint64_t)(v & ~0xFUL);
    if (type == 0x2 && bar < 5)                  /* 64 位 BAR：取高 32 位 */
        base |= ((uint64_t)d->bar[bar + 1]) << 32;
    return base;
}

/* 配置空间 0x3C：固件写入的 8259 IRQ 号；0xFF 表示未连线。 */
static unsigned int pci_read_irq_line(const struct pci_device *d)
{
    extern uint32_t pci_read_config(uint8_t, uint8_t, uint8_t, uint8_t);
    uint32_t w = pci_read_config(d->bus, d->slot, d->func, 0x3C);
    uint8_t line = (uint8_t)(w & 0xFF);
    return (line == 0xFF) ? 0u : (unsigned int)line;
}

/* 已绑定设备表：静态分配；绑定发生在启动期、数量有界，避免引入分配失败路径。 */
static struct pci_dev        g_bound_dev[PCI_BOUND_MAX];
static struct pci_bus        g_bound_bus[PCI_BOUND_MAX];
static struct resource       g_bound_res[PCI_BOUND_MAX][DEVICE_COUNT_RESOURCE];
static int                   g_bound_cnt = 0;
static struct pci_driver    *g_pci_drivers[PCI_DRIVER_MAX_SLOTS];
static int                   g_pci_driver_cnt = 0;

/* P1-24: 写 0xFFFFFFFF 回读求 BAR 尺寸（调用方须先关闭 MEM/IO 解码）。
   is64=1 表示 64 位 BAR，占用相邻两格。返回字节数；0 = 未实现/无法探测。 */
static uint64_t pci_bar_size(const struct pci_device *d, int bar, int *is64)
{
    extern uint32_t pci_read_config(uint8_t, uint8_t, uint8_t, uint8_t);
    extern void pci_write_config(uint8_t, uint8_t, uint8_t, uint8_t, uint32_t);
    uint8_t off = (uint8_t)(0x10 + bar * 4);
    *is64 = 0;

    uint32_t orig = pci_read_config(d->bus, d->slot, d->func, off);
    if (orig == 0 || orig == 0xFFFFFFFFu) return 0;

    if (orig & 0x1) {                                  /* I/O BAR：低 2 位非地址 */
        pci_write_config(d->bus, d->slot, d->func, off, 0xFFFFFFFFu);
        uint32_t mask = pci_read_config(d->bus, d->slot, d->func, off) & ~0x3u;
        pci_write_config(d->bus, d->slot, d->func, off, orig);
        return mask ? ((uint64_t)(~mask) + 1) : 0;
    }

    uint32_t type = (orig >> 1) & 0x3;
    if (type == 0x2) {
        if (bar >= 5) return 0;                        /* 64 位 BAR 缺高位槽 */
        *is64 = 1;
        uint8_t off_hi = (uint8_t)(off + 4);
        uint32_t orig_hi = pci_read_config(d->bus, d->slot, d->func, off_hi);
        pci_write_config(d->bus, d->slot, d->func, off, 0xFFFFFFFFu);
        pci_write_config(d->bus, d->slot, d->func, off_hi, 0xFFFFFFFFu);
        uint64_t mask = ((uint64_t)pci_read_config(d->bus, d->slot, d->func, off_hi) << 32) |
                        pci_read_config(d->bus, d->slot, d->func, off);
        pci_write_config(d->bus, d->slot, d->func, off, orig);
        pci_write_config(d->bus, d->slot, d->func, off_hi, orig_hi);
        mask &= ~0xFULL;
        return mask ? (~mask + 1) : 0;
    }
    if (type == 0x1) return 0;                         /* 旧式 1MB 以下 BAR：本层不支持 */

    pci_write_config(d->bus, d->slot, d->func, off, 0xFFFFFFFFu);
    uint32_t mask = pci_read_config(d->bus, d->slot, d->func, off) & ~0xFULL;
    pci_write_config(d->bus, d->slot, d->func, off, orig);
    return mask ? ((uint64_t)(~mask) + 1) : 0;
}

/* 由一个真实设备构造并填充 pci_dev。返回 NULL 表示槽位耗尽。 */
static struct pci_dev *pci_make_dev(const struct pci_device *d)
{
    if (g_bound_cnt >= PCI_BOUND_MAX) return NULL;
    int i = g_bound_cnt++;
    struct pci_dev *p = &g_bound_dev[i];
    struct pci_bus *b = &g_bound_bus[i];

    for (unsigned k = 0; k < sizeof(*p); k++) ((uint8_t *)p)[k] = 0;
    for (unsigned k = 0; k < sizeof(*b); k++) ((uint8_t *)b)[k] = 0;

    b->primary = d->bus; b->secondary = d->bus; b->subordinate = d->bus;
    INIT_LIST_HEAD(&b->devices);
    INIT_LIST_HEAD(&b->children);
    INIT_LIST_HEAD(&b->slots);
    p->bus = b;

    p->devfn               = (unsigned int)((d->slot << 3) | (d->func & 0x7));
    p->vendor              = d->vendor_id;
    p->device              = d->device_id;
    p->subsystem_vendor    = 0;          /* 枚举器未采集，保持 0（未知） */
    p->subsystem_device    = 0;
    p->class               = ((unsigned int)d->class_code << 16) |
                             ((unsigned int)d->subclass  << 8)  |
                             (unsigned int)d->prog_if;
    p->revision            = d->revision;
    p->hdr_type            = d->header_type;
    p->irq                 = pci_read_irq_line(d);
    p->cfg_size            = 256;
    p->dma_mask            = 0xFFFFFFFFFFFFFFFFULL;

    /* 填入真实 BAR 与尺寸（P1-24），供 pci_iomap / pci_request_regions 使用。
       探测期间关闭 MEM/IO 解码，结束后恢复命令字。 */
    extern uint32_t pci_read_config(uint8_t, uint8_t, uint8_t, uint8_t);
    extern void pci_write_config(uint8_t, uint8_t, uint8_t, uint8_t, uint32_t);
    uint32_t cmd_save = pci_read_config(d->bus, d->slot, d->func, 0x04);
    pci_write_config(d->bus, d->slot, d->func, 0x04, cmd_save & ~0x3u);

    for (int k = 0; k < DEVICE_COUNT_RESOURCE && k < 6; k++) {
        uint32_t raw = d->bar[k];
        struct resource *r = &g_bound_res[i][k];
        for (unsigned z = 0; z < sizeof(*r); z++) ((uint8_t *)r)[z] = 0;
        if (raw != 0 && raw != 0xFFFFFFFFu) {
            int is64 = 0;
            uint64_t size = pci_bar_size(d, k, &is64);
            if (size == 0) size = 1;                   /* 探测无回显：保守取 1 字节 */
            uint64_t start = (raw & 0x1) ? (uint64_t)(raw & ~0x3u)
                                         : pci_bar_mem_base(d, k);
            r->start = (resource_size_t)start;
            r->end   = (resource_size_t)(start + size - 1);
            r->flags = (raw & 0x1) ? IORESOURCE_IO : IORESOURCE_MEM;
            if (is64) {
                r->flags |= IORESOURCE_MEM_64;
                p->resource[k] = *r;
                k++;                                   /* 高 32 位槽已并入本 BAR */
                continue;
            }
        }
        p->resource[k] = *r;
    }
    pci_write_config(d->bus, d->slot, d->func, 0x04, cmd_save);
    /* 名字：厂商:设备，便于日志定位 */
    {
        static const char HX[17] = "0123456789abcdef";
        char *o = p->name;
        const char *pfx = "pci";
        while (*pfx) *o++ = *pfx++;
        o += 0;
        *o++ = ':';
        for (int s = 12; s >= 0; s -= 4) *o++ = HX[(d->vendor_id >> s) & 0xF];
        *o++ = ':';
        for (int s = 12; s >= 0; s -= 4) *o++ = HX[(d->device_id >> s) & 0xF];
        *o = 0;
    }
    return p;
}

/* 依次询问各驱动，直到某个 probe 成功；返回 1=已绑定。 */
static int pci_probe_device(const struct pci_device *d)
{
    extern int pci_device_total(void);
    extern struct pci_device *pci_device_at(int);
    (void)pci_device_total; (void)pci_device_at;

    for (int i = 0; i < g_pci_driver_cnt; i++) {
        struct pci_driver *drv = g_pci_drivers[i];
        if (!drv || !drv->probe || !drv->id_table) continue;

        const struct pci_device_id *hit = NULL;
        for (const struct pci_device_id *id = drv->id_table;
             !(id->vendor == 0 && id->device == 0 && id->class_mask == 0);
             id++) {
            if (pci_id_match(id, d)) { hit = id; break; }
        }
        if (!hit) continue;

        struct pci_dev *p = pci_make_dev(d);
        if (!p) {
            printk("[pci] 绑定槽位耗尽，%s 无法驱动 %04x:%04x\n",
                   drv->name ? drv->name : "?", (unsigned)d->vendor_id,
                   (unsigned)d->device_id);
            return 0;
        }
        /* 先登记归属：probe 内可能回调，remove 需知道归属。 */
        p->driver = drv;
        printk("[pci] %s 尝试驱动 %04x:%04x (bus%u slot%u func%u)\n",
               drv->name ? drv->name : "?", (unsigned)d->vendor_id,
               (unsigned)d->device_id, d->bus, d->slot, d->func);

        int rc = drv->probe(p, hit);
        if (rc == 0) {
            printk("[pci] %s 绑定 %04x:%04x 成功 (irq=%u)\n",
                   drv->name ? drv->name : "?", (unsigned)d->vendor_id,
                   (unsigned)d->device_id, p->irq);
            return 1;
        }
        /* probe 失败：归还槽位并继续下一个驱动（"驱动不了"不是致命错误）。 */
        printk("[pci] %s 无法驱动 %04x:%04x (rc=%d)，继续尝试其它驱动\n",
               drv->name ? drv->name : "?", (unsigned)d->vendor_id,
               (unsigned)d->device_id, rc);
        g_bound_cnt--;                 /* 刚分配的是最后一个槽 */
        if (&g_bound_dev[g_bound_cnt] != p) g_bound_cnt++;  /* 防御：非栈式则不动 */
    }
    return 0;
}

/* 注册驱动：入驱动表并对已枚举设备探测一次。返回绑定数；0=暂无匹配设备，不是错误。 */
int pci_register_driver(struct pci_driver *drv)
{
    if (!drv || !drv->name || !drv->probe) return -22 /* -EINVAL */;
    if (g_pci_driver_cnt >= PCI_DRIVER_MAX_SLOTS) {
        printk("[pci] 驱动表已满，%s 注册失败\n", drv->name);
        return -12 /* -ENOMEM */;
    }
    /* 重复注册幂等返回，避免 probe 重入 */
    for (int i = 0; i < g_pci_driver_cnt; i++)
        if (g_pci_drivers[i] == drv) return 0;

    g_pci_drivers[g_pci_driver_cnt++] = drv;
    atomic_fetch_add(&driver_count, 1);

    extern int pci_device_total(void);
    extern struct pci_device *pci_device_at(int);
    int total = pci_device_total();
    int bound = 0;
    for (int i = 0; i < total; i++) {
        struct pci_device *d = pci_device_at(i);
        if (d) bound += pci_probe_device(d);
    }
    printk("[pci] 驱动 %s 注册完成: 枚举 %d 个设备, 绑定 %d 个\n",
           drv->name, total, bound);
    return bound;
}

/* 注销驱动：对属于它的每个设备调用 remove，然后移出驱动表。 */
void pci_unregister_driver(struct pci_driver *drv)
{
    if (!drv) return;
    int removed = 0;
    for (int i = 0; i < g_bound_cnt; i++) {
        struct pci_dev *p = &g_bound_dev[i];
        if (p->driver == drv) {
            if (drv->remove) drv->remove(p);
            p->driver = NULL;
            removed++;
        }
    }
    for (int i = 0; i < g_pci_driver_cnt; i++) {
        if (g_pci_drivers[i] == drv) {
            g_pci_drivers[i] = g_pci_drivers[g_pci_driver_cnt - 1];
            g_pci_drivers[--g_pci_driver_cnt] = NULL;
            atomic_fetch_sub(&driver_count, 1);
            break;
        }
    }
    printk("[pci] 驱动 %s 已注销, 解绑 %d 个设备\n",
           drv->name ? drv->name : "?", removed);
}

/* 把 BAR 映射进内核虚拟空间；I/O 端口 BAR 需要 ioport_map，本层不支持，如实返回 NULL。 */
void __iomem *pci_iomap(struct pci_dev *dev, int bar, unsigned long maxlen)
{
    if (!dev || bar < 0 || bar >= DEVICE_COUNT_RESOURCE) return NULL;
    struct resource *r = &dev->resource[bar];
    if (!(r->flags & IORESOURCE_MEM) || r->end < r->start) return NULL;
    uint64_t len = (uint64_t)(r->end - r->start) + 1;
    if (maxlen != 0 && (uint64_t)maxlen < len) len = maxlen;
    return ioremap(r->start, (unsigned long)len);
}

void pci_iounmap(struct pci_dev *dev, void __iomem *addr)
{
    (void)dev;
    iounmap(addr);
}

/* 平台驱动：无 platform 设备枚举，故仅登记并明确打印未触发 probe。 */
int 平台_驱动注册(struct 平台_驱动 *drv)
{
    if (!drv || !drv->probe) return -22;
    printk("[platform] 驱动 %s 已登记（当前无平台设备枚举，未触发 probe）\n",
           drv->driver.name ? drv->driver.name : "?");
    return 0;
}

void 平台_驱动注销(struct 平台_驱动 *drv)
{
    (void)drv;
}

// ==================== [适配Aura调度引擎] 中断与任务集成 ====================

// 中断等待队列 (每个IRQ一个等待任务)
static uint32_t irq_wait_tasks[MAX_IRQ_VECTORS] = {0};

/* 中断完成标志：与槽数组同锁保护。只靠“槽是否被清”判因不够 —— 中断若落在
   「登记槽」与「任务真正睡下」之间，sched_wake 会因任务仍在运行被丢弃
   (状态交换失败)，入睡前的完成标志复查才是这段窗口的唯一出路。
   故中断侧只置本标志，等待侧用标志判因，不用槽是否被清来猜。 */
static bool irq_wait_completed[MAX_IRQ_VECTORS] = {false};

/* 等待槽锁：置槽必须与“中断到达”互斥。原写法先置 tid 再睡，两步之间到达的
   中断 wake 的是还没睡下的任务 —— 唤醒丢失，等待方永久挂起。 */
static aura_spinlock_t irq_wait_lock;

// 在中断处理程序中唤醒等待的任务
static inline void irq_wake_waiter(unsigned int irq) {
    if (irq >= MAX_IRQ_VECTORS) return;
    
    unsigned long flags = aura_spin_lock_irqsave(&irq_wait_lock);
    uint32_t tid = irq_wait_tasks[irq];
    /* 无人在等时不能置完成位，否则下一个等待者会把旧事件当成本次到达。
       槽留到等待方醒来自己清：先清槽会让新等待者抢在本次完成被消费前入槽。 */
    if (tid != 0) {
        irq_wait_completed[irq] = true;
    }
    aura_spin_unlock_irqrestore(&irq_wait_lock, flags);
    
    // sched_wake 会取调度器锁，放在关中断临界区外调用
    if (tid != 0) {
        sched_wake(tid);
    }
}

// 等待中断 (阻塞当前任务)
static inline int irq_wait(unsigned int irq, uint32_t timeout_ms) {
    if (irq >= MAX_IRQ_VECTORS) return -1;
    
    uint32_t tid = sched_current_tid();
    
    unsigned long flags = aura_spin_lock_irqsave(&irq_wait_lock);
    if (irq_wait_tasks[irq] != 0) {
        aura_spin_unlock_irqrestore(&irq_wait_lock, flags);
        return -EBUSY;
    }
    /* 顺序固定：先清完成标志、再登记槽。反过来（先登记再清）会让中断恰好落在
       两行之间置的位被清掉，已到达的事件被当成未到达，白等整超时。 */
    irq_wait_completed[irq] = false;
    irq_wait_tasks[irq] = tid;
    aura_spin_unlock_irqrestore(&irq_wait_lock, flags);
    
    /* 登记与入睡之间中断可能已到达：此时 sched_wake 打空，若直接睡就会白等
       整超时。先持锁复查完成标志，已置位就不再入睡（照 wait_for_irq 的写法）。 */
    flags = aura_spin_lock_irqsave(&irq_wait_lock);
    bool completed = irq_wait_completed[irq];
    aura_spin_unlock_irqrestore(&irq_wait_lock, flags);
    
    if (!completed) {
        // 入参是毫秒，走 sched_sleep_ms；原实现按 tick 直接交给 sched_sleep
        sched_sleep_ms(timeout_ms);
        flags = aura_spin_lock_irqsave(&irq_wait_lock);
        completed = irq_wait_completed[irq];
        aura_spin_unlock_irqrestore(&irq_wait_lock, flags);
    }
    
    /* 收尾：无论中断还是超时都由等待方摘槽并清标志。留着槽会让下次中断去唤醒
       一个早已超时、tid 可能已被复用的任务。 */
    flags = aura_spin_lock_irqsave(&irq_wait_lock);
    if (irq_wait_tasks[irq] == tid) {
        irq_wait_tasks[irq] = 0;
    }
    irq_wait_completed[irq] = false;
    aura_spin_unlock_irqrestore(&irq_wait_lock, flags);
    
    return completed ? 0 : -ETIMEDOUT;
}

/* 初始化设备对象：分配 device_private（knode_device/class_node 等链表节点都在其中）
   并初始化内嵌 kobject。device_register/device_create 依赖 dev->p 非空；
   原实现是运行库桩里的空函数，导致注册路径解引用 NULL。 */
void device_initialize(struct device *dev) {
    if (!dev) return;
    if (!dev->p) {
        dev->p = kcalloc(1, sizeof(*dev->p), GFP_KERNEL);
        if (dev->p) {
            INIT_LIST_HEAD(&dev->p->knode_driver);
            INIT_LIST_HEAD(&dev->p->knode_bus);
            INIT_LIST_HEAD(&dev->p->knode_device);
            INIT_LIST_HEAD(&dev->p->class_node);
            INIT_LIST_HEAD(&dev->p->deferred_probe);
            dev->p->device = dev;
        }
    }
    kobject_init(&dev->kobj, NULL);
}

int device_register(struct device *dev) {
    if (!dev) return -EINVAL;
    
    device_initialize(dev);
    if (!dev->p) return -ENOMEM;
    
    // kobject + sysfs
    if (dev->kobj.parent == NULL && dev->parent) {
        dev->kobj.parent = &dev->parent->kobj;
    }
    if (dev->kobj.kset == NULL && devices_kset) {
        dev->kobj.kset = devices_kset;
    }
    
    int err = kobject_add(&dev->kobj, dev->kobj.parent, "%s", dev->init_name);
    if (err) {
        printk("device: kobject添加失败 %d\n", err);
        return err;
    }
    
    // 添加到设备列表
    list_add_tail(&dev->p->knode_device, &device_list);
    atomic_inc(&device_count);
    
    // 发送add uevent
    kobject_uevent(&dev->kobj, KOBJ_ADD);
    
    // 尝试匹配驱动
    if (dev->bus) {
        struct device_driver *drv;
        list_for_each_entry(drv, &driver_list, p->knode_driver) {
            if (dev->bus->match && dev->bus->match(dev, drv) == 0) {
                dev->driver = drv;
                if (drv->probe) {
                    int ret = drv->probe(dev);
                    if (ret) {
                        /* probe 失败不得假成功：原写法丢弃返回值、照样发 BIND 并返回 0，
                           用户态以为设备可用，卸载时还会对未初始化成功的驱动调 remove。
                           这里摘掉归属、不发 BIND，并把设备从 sysfs/device_list 撤回，
                           保持“出错即未注册”的契约后把错误码交给调用方。 */
                        dev->driver = NULL;
                        printk("device: '%s' 探测失败 %d，撤回注册\n", dev->init_name, ret);
                        /* 上面已发过 KOBJ_ADD，撤注册必须补 KOBJ_REMOVE：
                           否则用户态 uevent 记录里残留一个 sysfs 里已不存在的设备。 */
                        kobject_uevent(&dev->kobj, KOBJ_REMOVE);
                        list_del(&dev->p->knode_device);
                        atomic_dec(&device_count);
                        kobject_del(&dev->kobj);
                        /* kobj.name 是 kobject_add→kobject_set_name 里 strdup 出来的；
                           调用方 device_create 的失败分支只 kfree(dev)/dev->p，
                           这里不释放就每失败一次泄漏一份名字缓冲。 */
                        kfree((void *)dev->kobj.name);
                        dev->kobj.name = NULL;
                        return ret;
                    }
                }
                // 发送bind uevent
                kobject_uevent(&dev->kobj, KOBJ_BIND);
                break;
            }
        }
    }
    
    return 0;
}

void device_unregister(struct device *dev) {
    if (!dev) return;
    
    // 发送unbind uevent
    if (dev->driver) {
        kobject_uevent(&dev->kobj, KOBJ_UNBIND);
    }
    
    // 发送remove uevent
    kobject_uevent(&dev->kobj, KOBJ_REMOVE);
    
    if (dev->driver && dev->driver->remove) {
        dev->driver->remove(dev);
    }
    
    if (dev->p) {
        list_del(&dev->p->knode_device);
        atomic_dec(&device_count);
    }
    
    // 从sysfs移除
    kobject_del(&dev->kobj);
}

int driver_register(struct device_driver *drv) {
    if (!drv) return -EINVAL;
    
    /* 【稳定性】drv->p 指向链表节点, 未初始化时是 NULL: 下面 list_add_tail 会
       往空指针里写, 表现为"链表随机损坏 → 崩点飘移"。与设备侧同法就地兜底。 */
    if (!drv->p) {
        drv->p = kcalloc(1, sizeof(*drv->p), GFP_KERNEL);
        if (!drv->p) return -ENOMEM;
        INIT_LIST_HEAD(&drv->p->knode_driver);
        INIT_LIST_HEAD(&drv->p->knode_bus);
        INIT_LIST_HEAD(&drv->p->klist_devices.k_list);
    }
    /* bus 未绑定时的驱动只登记, 不参与匹配(原写法在 NULL==NULL 时
       会去解引用 drv->bus->match)。 */
    if (!drv->bus) {
        list_add_tail(&drv->p->knode_driver, &driver_list);
        atomic_inc(&driver_count);
        return 0;
    }
    
    list_add_tail(&drv->p->knode_driver, &driver_list);
    atomic_inc(&driver_count);
    
    // 尝试匹配设备
    struct device *dev;
    list_for_each_entry(dev, &device_list, p->knode_device) {
        if (dev->bus == drv->bus && drv->bus->match) {
            if (drv->bus->match(dev, drv) == 0) {
                dev->driver = drv;
                if (drv->probe) {
                    /* probe 失败不得算绑定：原写法丢弃返回值，dev->driver 仍指向
                       没初始化成功的驱动，后续 remove/suspend 落到半初始化状态。
                       与 device_register 那条匹配路径同口径：失败即摘掉归属。 */
                    int ret = drv->probe(dev);
                    if (ret) {
                        dev->driver = NULL;
                        printk("driver: '%s' 探测设备 '%s' 失败 %d，跳过绑定\n",
                               drv->name ? drv->name : "?",
                               dev->init_name ? dev->init_name : "?", ret);
                        continue;
                    }
                }
            }
        }
    }
    
    return 0;
}

void driver_unregister(struct device_driver *drv) {
    if (!drv) return;
    
    /* 未经 driver_register 或已注销时 p 为 NULL：直接摘链会往空指针里写。 */
    if (!drv->p) return;
    
    /* 先解绑归属本驱动的设备：只摘驱动链表的话，device_list 里会留下指向
       已注销驱动的悬垂指针，后续 suspend/pm 回调落到野地址。 */
    struct device *dev, *tmp;
    list_for_each_entry_safe(dev, tmp, &device_list, p->knode_device) {
        if (dev->driver != drv) continue;
        /* 必须先摘归属再调 remove：remove 回调常按常见写法调用
           device_unregister(dev)，若此时 dev->driver 仍指向本驱动，
           device_unregister 会再调一次同一个 remove（双重清理，最坏无限递归）；
           提前置空也保证 remove 若释放了 dev，本循环之后不再写它。 */
        dev->driver = NULL;
        if (drv->remove) {
            drv->remove(dev);
        }
    }
    
    list_del(&drv->p->knode_driver);
    atomic_dec(&driver_count);
}

// ==================== 示例驱动实现 ====================

// 中断处理函数前向声明
static irqreturn_t 示例_pci_interrupt(int irq, void *dev_id);
static irqreturn_t 示例_平台_interrupt(int irq, void *dev_id);

// 示例PCI中断处理（占位符）
static irqreturn_t 示例_pci_interrupt(int irq, void *dev_id) {
    (void)irq; (void)dev_id;
    return IRQ_HANDLED;
}

// 示例平台中断处理（占位符）
static irqreturn_t 示例_平台_interrupt(int irq, void *dev_id) {
    (void)irq; (void)dev_id;
    return IRQ_HANDLED;
}

// 示例PCI驱动
static int 示例_pci_probe(struct pci_dev *pdev, const struct pci_device_id *ent) {
    int err;
    
    err = pci_enable_device(pdev);
    if (err) {
        return err;
    }
    
    pci_set_master(pdev);
    
    // 请求IO区域
    err = pci_request_regions(pdev, "示例_pci");
    if (err) {
        pci_disable_device(pdev);
        return err;
    }
    
    // 设置DMA掩码
    if (pci_set_dma_mask(pdev, DMA_BIT_MASK(64)) ||
        pci_set_consistent_dma_mask(pdev, DMA_BIT_MASK(64))) {
        if (pci_set_dma_mask(pdev, DMA_BIT_MASK(32)) ||
            pci_set_consistent_dma_mask(pdev, DMA_BIT_MASK(32))) {
            err = -EIO;
            goto err_release_regions;
        }
    }
    
    // 映射BAR
    void __iomem *ioaddr = pci_iomap(pdev, 0, 0);
    if (!ioaddr) {
        err = -EIO;
        goto err_release_regions;
    }
    
    // 申请中断
    err = request_irq(pdev->irq, 示例_pci_interrupt, IRQF_SHARED,
                      "示例_pci", pdev);
    if (err) {
        goto err_iounmap;
    }
    
    // 设备初始化成功
    return 0;
    
err_iounmap:
    pci_iounmap(pdev, ioaddr);
err_release_regions:
    pci_release_regions(pdev);
    pci_disable_device(pdev);
    return err;
}

static void 示例_pci_remove(struct pci_dev *pdev) {
    free_irq(pdev->irq, pdev);
    pci_release_regions(pdev);
    pci_disable_device(pdev);
}

static const struct pci_device_id 示例_pci_ids[] = {
    { 0x1234, 0x5678, PCI_ANY_ID, PCI_ANY_ID, 0, 0, 0UL },
    { 0, }
};

static struct pci_driver 示例_pci_driver = {
    .name       = "示例_pci",
    .id_table   = 示例_pci_ids,
    .probe      = 示例_pci_probe,
    .remove     = 示例_pci_remove,
};

// 示例平台驱动
static int 示例_平台_probe(struct 平台_设备 *pdev) {
    struct resource *res;
    int irq;
    
    // 获取资源
    res = 平台_取资源(pdev, IORESOURCE_MEM, 0);
    if (!res) {
        return -ENODEV;
    }
    
    irq = 平台_取中断号(pdev, 0);
    if (irq < 0) {
        return irq;
    }
    
    // 申请IO内存
    if (!request_mem_region(res->start, resource_size(res), pdev->name)) {
        return -EBUSY;
    }
    
    void __iomem *base = ioremap(res->start, resource_size(res));
    if (!base) {
        release_mem_region(res->start, resource_size(res));
        return -ENOMEM;
    }
    
    // 申请中断
    int ret = request_irq(irq, 示例_平台_interrupt, 0, pdev->name, pdev);
    if (ret) {
        iounmap(base);
        release_mem_region(res->start, resource_size(res));
        return ret;
    }
    
    return 0;
}

static int 示例_平台_remove(struct 平台_设备 *pdev) {
    // 清理资源
    return 0;
}

static const struct of_device_id 示例_平台_of_match[] = {
    { .compatible = "example,platform-device", },
    { }
};

static struct 平台_驱动 示例_平台_driver = {
    .probe      = 示例_平台_probe,
    .remove     = 示例_平台_remove,
    .driver     = {
        .name   = "示例_platform",
        .of_match_table = 示例_平台_of_match,
    },
};

// 示例字符设备驱动
static int 示例_chr_open(struct inode *inode, struct file *filp) {
    return 0;
}

static int 示例_chr_release(struct inode *inode, struct file *filp) {
    return 0;
}

static ssize_t 示例_chr_read(struct file *filp, char __user *buf,
                                 size_t count, loff_t *f_pos) {
    return 0;
}

static ssize_t 示例_chr_write(struct file *filp, const char __user *buf,
                                  size_t count, loff_t *f_pos) {
    return count;
}

static long 示例_chr_ioctl(struct file *filp, unsigned int cmd,
                               unsigned long arg) {
    return 0;
}

static const struct file_operations 示例_chr_fops = {
    .owner          = THIS_MODULE,
    .open           = 示例_chr_open,
    .release        = 示例_chr_release,
    .read           = 示例_chr_read,
    .write          = 示例_chr_write,
    .unlocked_ioctl = 示例_chr_ioctl,
    .llseek         = no_llseek,
};

static int 示例_chr_major = 0;

static int __init 示例_chr_init(void) {
    int ret = register_chrdev(0, "示例_chr", &示例_chr_fops);
    if (ret < 0) {
        return ret;
    }
    示例_chr_major = ret;
    return 0;
}

static void __exit 示例_chr_exit(void) {
    unregister_chrdev(示例_chr_major, "示例_chr");
}

// ==================== 驱动初始化 ====================
// driver_core_init 和 driver_core_exit 定义在文件末尾
int driver_core_init(void);
void driver_core_exit(void);

// ============================================================================
// AuraOS 统一驱动初始化管理
// ============================================================================

// 外部驱动初始化函数声明
extern int keyboard_mouse_init(void);
extern int usb_init(void);
extern int usb_xhci_init(void);   /* 自研 xHCI 键盘驱动 */
extern int gpu_init(void);

// 网卡驱动
extern int e1000e_init(void);
extern int virtio_net_init(void);          /* 虚拟机半虚拟化网卡（legacy 接口） */

// 存储驱动
extern int ahci_init(void);
extern int nvme_init(void);

// 驱动类型枚举（已在Aura内核唯一总契约头.h中定义）
#ifndef _DRIVER_CATEGORY_DEFINED
enum driver_category {
    DRIVER_CORE = 0,        // 核心驱动
    DRIVER_BUS,             // 总线驱动
    DRIVER_INPUT,           // 输入设备
    DRIVER_USB,             // USB设备
    DRIVER_NET,             // 网络设备
    DRIVER_STORAGE,         // 存储设备
    DRIVER_GPU,             // 显卡驱动
    DRIVER_MISC,            // 杂项驱动
    DRIVER_CATEGORY_COUNT
};
#define _DRIVER_CATEGORY_DEFINED
#endif

// 驱动初始化项
struct driver_init_entry {
    const char *name;
    int (*init_func)(void);
    int (*exit_func)(void);
    enum driver_category category;
    bool required;          // 是否必需
    bool initialized;       // 是否已初始化
    int priority;           // 优先级 (越小越早)
    /* 延迟探测：true = 不在启动关键路径上，等桌面/终端已经上屏
       之后再由后台任务 probe。启动耗时实测 probe 独占 1036ms/1753ms，
       而其中 USB 控制器复位超时 300ms、网卡复位/链路等待都在"等不存在的
       硬件"——这些设备在开屏那一刻根本不需要就绪。 */
    bool defer;
};

// 驱动初始化表
/* 仅"设备驱动核心"必需；外设缺失只打印失败并继续，不能让整体初始化失败。 */
static struct driver_init_entry driver_init_table[] = {
    // 核心驱动 (优先级 0-10)
    {"设备驱动核心", driver_core_init, NULL, DRIVER_CORE, true, false, 0, false},
    
    // 总线驱动 (优先级 10-20)
    
    // 输入设备 (优先级 20-30)
    /* 已改为自注册，不再在此点名。 */
    
    // USB设备 (优先级 30-40)
    /* 延迟：xHCI 复位预算是 300ms，机器上没有可用控制器时这 300ms 纯白等，
       而 USB 键鼠晚 0.3 秒可用用户完全感知不到（PS/2 键鼠在关键路径上）。 */
    /* 已改为自注册，不再在此点名。 */
    
    // 显卡驱动 (优先级 40-50)
    /* 已改为自注册，不再在此点名。 */
    
    // 网络设备 (优先级 50-60)
    /* virtio-net 排在 e1000e 之前：虚拟机里它是半虚拟化首选；无设备时 init 返回
       -1，驱动框架按"可选驱动失败"处理，不影响 e1000e 继续探测。
       两者都延迟：网络栈在阶段17 只做协议初始化，真正收发要等用户态用网，
       而网卡 probe 会做复位+链路等待，是最没必要挡在开屏前面的开销。 */
    /* 已改为自注册，不再在此点名。 */
    /* 已改为自注册，不再在此点名。 */
    
    // 存储设备 (优先级 60-70)
    /* 存储【不能】延迟：阶段18 挂载根文件系统就在这里之后。 */
    /* 已改为自注册，不再在此点名。 */
    /* NVMe 已启用：nvme.c 的实现从 #if 0 恢复，扇区读按 PRP 2 页上限
       自动分批。真机基本只有 NVMe —— 这是"能在任何电脑上跑"的前置条件。
       重复调用是幂等的（nvme_init 内部按 valid+reg 直接返回），块层 blk_nvme_init
       还会再调一次。 */
    /* NVMe 已改为自注册（见 nvme_模块注册总线），不再在此点名。 */
    
    // 结束标记
    {NULL, NULL, NULL, DRIVER_MISC, false, false, 0, false}
};

// 按优先级排序驱动
static void driver_init_sort(void) {
    int count = 0;
    while (driver_init_table[count].name != NULL) count++;
    
    for (int i = 0; i < count - 1; i++) {
        for (int j = 0; j < count - i - 1; j++) {
            if (driver_init_table[j].priority > driver_init_table[j + 1].priority) {
                struct driver_init_entry temp = driver_init_table[j];
                driver_init_table[j] = driver_init_table[j + 1];
                driver_init_table[j + 1] = temp;
            }
        }
    }
}

// 初始化所有驱动
int aura_drivers_init(void) {
    int success_count = 0;
    int fail_count = 0;
    int skip_count = 0;
    int defer_count = 0;
    
    driver_init_sort();
    
    for (int i = 0; driver_init_table[i].name != NULL; i++) {
        struct driver_init_entry *entry = &driver_init_table[i];
        
        if (entry->initialized) {
            skip_count++;
            continue;
        }
        
        
        if (entry->init_func == NULL) {
            printk("跳过 (无初始化函数)\n");
            skip_count++;
            continue;
        }

        /* 延迟探测的驱动不在启动关键路径上：开屏前不碰，交给
           aura_drivers_init_deferred() 在桌面/终端上屏之后再做。 */
        if (entry->defer) {
            defer_count++;
            continue;
        }

        printk("  [驱动] %s ... ", entry->name);
        /* 逐个驱动计时。启动耗时表里"驱动程序加载(probe)"
           独占 1036ms（总 1753ms 的 59%），但没有分项数据就只能猜是哪一个。
           这里把每个 probe 的实际耗时代打进同一行，下次启动即可定位。 */
        {
            extern uint64_t 平台_取微秒(void);
            uint64_t d0 = 平台_取微秒();
            int ret = entry->init_func();
            uint64_t d1 = 平台_取微秒();
            unsigned long ms = (unsigned long)((d1 > d0 ? d1 - d0 : 0) / 1000);
            if (ret == 0) {
                entry->initialized = true;
                success_count++;
                printk("OK (%lu ms)\n", ms);
            } else {
                fail_count++;
                if (entry->required) {
                    printk("失败 (必需驱动, %lu ms)\n", ms);
                    return -1;
                } else {
                    printk("失败 (可选驱动, %lu ms)\n", ms);
                }
            }
        }
    }
    
    /* 【自注册执行点】内置表跑完后，再跑"驱动自己登记"的项。
       迁移中的驱动（如 NVMe）已从内置表移除，改在自身模块注册时登记。 */
    (void)驱动_执行运行时登记();

    printk("驱动管理: 初始化完成 - 成功:%d 失败:%d 跳过:%d 延迟:%d\n",
           success_count, fail_count, skip_count, defer_count);
    if (defer_count)
        printk("驱动管理: %d 个可选驱动(USB/网络)推迟到界面就绪后探测\n",
               defer_count);

    return 0;
}

/* ============================================================================
 * 延迟探测：把"不在启动关键路径上"的驱动挪到界面已经上屏之后再做。
 * ----------------------------------------------------------------------------
 * 为什么拆两段：启动耗时表里 probe 独占 1036ms/1753ms，而 USB 控制器复位
 * 超时（300ms）、网卡复位/链路等待都在等一台可能根本没插的设备。这段时间
 * 用户看到的是空白屏幕，收益为零。拆开之后开屏不等它们，它们在后台补上。
 *
 * 为什么不用 printk：此时桌面/终端已经把画面画上去了，printk 同时写串口和
 * fbcon，会直接糊到用户界面上。这里一律只走 dbg_putchar（轮询 COM1，不碰
 * 帧缓冲），日志照样能在串口里查到。
 * ==========================================================================*/
static void probe_serial(const char *s) {
    extern int dbg_putchar(int c);
    while (s && *s) dbg_putchar(*s++);
}

int aura_drivers_init_deferred(void) {
    int ok = 0, bad = 0;
    char line[192];

    for (int i = 0; driver_init_table[i].name != NULL; i++) {
        struct driver_init_entry *entry = &driver_init_table[i];
        if (!entry->defer || entry->initialized || !entry->init_func) continue;

        snprintf(line, sizeof(line), "  [延迟探测] %s ... ", entry->name);
        probe_serial(line);

        extern uint64_t 平台_取微秒(void);
        uint64_t d0 = 平台_取微秒();
        int ret = entry->init_func();
        uint64_t d1 = 平台_取微秒();
        unsigned long ms = (unsigned long)((d1 > d0 ? d1 - d0 : 0) / 1000);

        if (ret == 0) {
            entry->initialized = true;
            ok++;
            snprintf(line, sizeof(line), "OK (%lu ms)\n", ms);
        } else {
            bad++;
            snprintf(line, sizeof(line), "失败 (%lu ms)\n", ms);
        }
        probe_serial(line);
    }

    /* 【自注册·延迟项】内置表的延迟驱动跑完后，再跑"自注册且标记延迟"的驱动
       （virtio-net / e1000e / USB）。必须放在 return 之前 —— 放后面是不可达
       代码，会被编译器直接丢弃，表现为"延迟驱动从未被探测"。 */
    (void)驱动_执行运行时延迟登记();

    snprintf(line, sizeof(line), "  [延迟探测] 完成: 成功 %d, 失败 %d\n", ok, bad);
    probe_serial(line);
    return ok;
}

// 获取驱动初始化状态
bool aura_driver_is_initialized(const char *name) {
    for (int i = 0; driver_init_table[i].name != NULL; i++) {
        if (strcmp(driver_init_table[i].name, name) == 0) {
            return driver_init_table[i].initialized;
        }
    }
    return false;
}

// 列出所有驱动状态
void aura_drivers_list_status(void) {
    printk("驱动状态列表:\n");
    printk("%-20s %-10s %-8s\n", "驱动名称", "类别", "状态");
    printk("------------------------------------------------\n");
    
    const char *category_names[] = {
        "核心", "总线", "输入", "USB", "网络", "存储", "XK", "杂项"
    };
    
    for (int i = 0; driver_init_table[i].name != NULL; i++) {
        struct driver_init_entry *entry = &driver_init_table[i];
        const char *status = entry->initialized ? "已加载" : "未加载";
        const char *category = category_names[entry->category];
        
        printk("%-20s %-10s %-8s\n", entry->name, category, status);
    }
}

// 按类别初始化驱动
int aura_drivers_init_category(enum driver_category category) {
    int count = 0;
    
    for (int i = 0; driver_init_table[i].name != NULL; i++) {
        struct driver_init_entry *entry = &driver_init_table[i];
        
        if (entry->category == category && !entry->initialized) {
            if (entry->init_func) {
                int ret = entry->init_func();
                if (ret == 0) {
                    entry->initialized = true;
                    count++;
                }
            }
        }
    }
    
    return count;
}

// ============================================================================
// 网卡：统一由 驱动文件/e1000e.c 负责（本文件不提供任何网卡驱动）
// ============================================================================

/* e1000e_init 由独立 e1000e.c 实现(同符号名链接解析) */

// 存储驱动占位

/* ahci_init 由独立 ahci.c 实现(同符号名链接解析) */

// 键盘鼠标驱动已迁至 驱动文件/ps2_km.c（勿在本文件重复定义）











// USB：控制器与 HID 键盘统一由 驱动文件/usb_xhci.c 负责，本文件不重复实现

// 显卡驱动已迁至 驱动文件/Aura显示.c（勿在本文件重复定义）

// ============================================================================
// 设备类(class)机制
// ============================================================================

#define MAX_CLASSES 32

static struct class *class_list[MAX_CLASSES];
static int class_count = 0;
static spinlock_t class_lock;

// 注册设备类
int class_register(struct class *cls) {
    if (!cls) return -EINVAL;
    
    /* 容量判定必须在分配与 kset_register 之前完成：kset_register 成功就会把
       kset 记进全局 kset_list(1301-1303)，那时再因容量不足回滚，得同步从
       kset_list 摘除并回退 kset_count —— 漏一处就是悬垂指针、名额只增不减。
       锁内只判数，分配与建目录会睡眠，仍放在锁外。 */
    spin_lock(&class_lock);
    if (class_count >= MAX_CLASSES) {
        spin_unlock(&class_lock);
        return -ENOMEM;
    }
    spin_unlock(&class_lock);
    
    /* 分配、strdup 与 kset_register（内部建 sysfs 目录再 kcalloc）都可能睡眠，
       不能放在 class_lock 里 —— 多核并发注册会硬死锁，全局 class 锁永久占用。
       锁内只做 class_list 插入。 */
    if (!cls->p) {
        cls->p = kcalloc(1, sizeof(struct class_private), GFP_KERNEL);
        if (!cls->p) {
            return -ENOMEM;
        }
    }
    
    char name[64];
    snprintf(name, sizeof(name), "class/%s", cls->name);
    cls->p->class_subsys.kobj.name = strdup(name);
    
    INIT_LIST_HEAD(&cls->p->class_devices);
    INIT_LIST_HEAD(&cls->p->class_interfaces);
    
    spin_lock(&class_lock);
    /* 二次判定：上面判数到插入之间可能被并发注册占满。此处 kset 还没有注册，
       失败只需释放本次分配，不牵扯 kset_list，也不留半注册状态。 */
    if (class_count >= MAX_CLASSES) {
        spin_unlock(&class_lock);
        kfree((void *)cls->p->class_subsys.kobj.name);
        cls->p->class_subsys.kobj.name = NULL;
        kfree(cls->p);
        cls->p = NULL;
        return -ENOMEM;
    }
    /* 先占 class_list 名额再建 sysfs：两个全局表（class_list/kset_list）要么
       都进、要么都不进，没有“先注册再拆”的中间态。 */
    class_list[class_count++] = cls;
    spin_unlock(&class_lock);
    
    kset_register(&cls->p->class_subsys);
    
    printk("class: 注册设备类 '%s'\n", cls->name);
    return 0;
}

// 注销设备类
void class_unregister(struct class *cls) {
    if (!cls) return;
    
    spin_lock(&class_lock);
    for (int i = 0; i < class_count; i++) {
        if (class_list[i] == cls) {
            class_list[i] = class_list[--class_count];
            break;
        }
    }
    spin_unlock(&class_lock);
    
    if (cls->p) {
        kset_unregister(&cls->p->class_subsys);
        kfree(cls->p);
        cls->p = NULL;
    }
    
    printk("class: 注销设备类 '%s'\n", cls->name);
}

// 创建设备类
struct class *class_create(const char *name) {
    struct class *cls = kcalloc(1, sizeof(*cls), GFP_KERNEL);
    if (!cls) return NULL;
    
    cls->name = strdup(name);
    
    if (class_register(cls)) {
        kfree(cls);
        return NULL;
    }
    
    return cls;
}

// 销毁设备类
void class_destroy(struct class *cls) {
    if (!cls) return;
    
    class_unregister(cls);
    kfree((void *)cls->name);
    kfree(cls);
}

// 在class下创建设备
struct device *device_create(struct class *cls, struct device *parent,
                             dev_t devt, void *drvdata,
                             const char *fmt, ...) {
    if (!cls) return NULL;
    
    struct device *dev = kcalloc(1, sizeof(*dev), GFP_KERNEL);
    if (!dev) return NULL;
    device_initialize(dev);                 /* class_node 在 device_private 里，登记前必须先分配 */
    if (!dev->p) {
        kfree(dev);
        return NULL;
    }
    
    va_list args;
    va_start(args, fmt);
    vsnprintf(dev->init_name, sizeof(dev->init_name), fmt, args);
    va_end(args);
    
    dev->class = cls;
    dev->parent = parent;
    dev->devt = devt;
    dev->driver_data = drvdata;
    
    if (device_register(dev)) {
        kfree(dev->p);
        kfree(dev);
        return NULL;
    }
    if (cls->p) {
        list_add_tail(&dev->p->class_node, &cls->p->class_devices);
    }
    
    printk("class: 在'%s'下创建设备 '%s'\n", cls->name, dev->init_name);
    return dev;
}

// 销毁class设备
void device_destroy(struct class *cls, dev_t devt) {
    /* class 未注册或已 class_unregister（p 被 kfree 并置 NULL）时，直接遍历
       cls->p->class_devices 等于解引用空指针，链表节点也已随 p 一起释放。 */
    if (!cls || !cls->p) return;
    
    struct device *dev;
    list_for_each_entry(dev, &cls->p->class_devices, p->class_node) {
        if (dev->devt == devt) {
            device_unregister(dev);
            list_del(&dev->p->class_node);
            kfree(dev);
            break;
        }
    }
}

// 前向声明（定义在后面）
const struct of_device_id *of_match_device(const struct of_device_id *matches, const struct device *dev);
const struct acpi_device_id *acpi_match_device(const struct acpi_device_id *matches, const struct device *dev);

// ============================================================================
// 总线匹配机制
// ============================================================================

// 标准总线匹配函数 - 按名称匹配
int bus_match_by_name(struct device *dev, struct device_driver *drv) {
    if (!dev || !drv) return -EINVAL;
    
    if (dev->of_node && drv->of_match_table) {
        const struct of_device_id *match = of_match_device(drv->of_match_table, dev);
        if (match) {
            dev->of_match = match;
            return 0;
        }
    }
    
    if (dev->fwnode && drv->acpi_match_table) {
        const struct acpi_device_id *match = acpi_match_device(drv->acpi_match_table, dev);
        if (match) {
            dev->acpi_match = match;
            return 0;
        }
    }
    
    if (drv->id_table) {
        const struct device_id *id = drv->id_table;
        while (id->name[0]) {
            if (strcmp(dev->init_name, id->name) == 0) {
                return 0;
            }
            id++;
        }
    }
    
    if (drv->name && strcmp(dev->init_name, drv->name) == 0) {
        return 0;
    }
    
    return -ENODEV;
}

// 设备树匹配
const struct of_device_id *of_match_device(const struct of_device_id *matches,
                                           const struct device *dev) {
    if (!matches || !dev || !dev->of_node) return NULL;
    
    const struct of_device_id *id;
    for (id = matches; id->compatible[0]; id++) {
        if (dev->of_node->compatible &&
            strcmp(dev->of_node->compatible, id->compatible) == 0) {
            return id;
        }
    }
    
    return NULL;
}

// ACPI匹配
const struct acpi_device_id *acpi_match_device(const struct acpi_device_id *matches,
                                               const struct device *dev) {
    if (!matches || !dev || !dev->fwnode) return NULL;
    
    const struct acpi_device_id *id;
    for (id = matches; id->id[0]; id++) {
        // 简化匹配
        if (strcmp(dev->fwnode->name, id->id) == 0) {
            return id;
        }
    }
    
    return NULL;
}

// 总线设备探测
int bus_probe_device(struct device *dev) {
    if (!dev || !dev->bus) return -EINVAL;
    
    struct bus_type *bus = dev->bus;
    struct device_driver *drv;
    int ret = -ENODEV;
    
    list_for_each_entry(drv, &driver_list, p->knode_driver) {
        if (drv->bus != bus) continue;
        
        ret = bus_match_by_name(dev, drv);
        if (ret == 0) {
            dev->driver = drv;
            
            if (bus->probe) {
                ret = bus->probe(dev);
            } else if (drv->probe) {
                ret = drv->probe(dev);
            }
            
            if (ret == 0) {
                dev->state = DEVICE_STATE_ACTIVE;
                kobject_uevent(&dev->kobj, KOBJ_BIND);
                printk("bus: 设备 '%s' 绑定驱动 '%s'\n", dev->init_name, drv->name);
            } else {
                dev->driver = NULL;
            }
            break;
        }
    }
    
    return ret;
}

// 总线驱动探测
int bus_probe_driver(struct device_driver *drv) {
    if (!drv || !drv->bus) return -EINVAL;
    
    struct bus_type *bus = drv->bus;
    struct device *dev;
    int count = 0;
    
    list_for_each_entry(dev, &device_list, p->knode_device) {
        if (dev->bus != bus || dev->driver) continue;
        
        if (bus_match_by_name(dev, drv) == 0) {
            dev->driver = drv;
            
            int ret = 0;
            if (bus->probe) {
                ret = bus->probe(dev);
            } else if (drv->probe) {
                ret = drv->probe(dev);
            }
            
            if (ret == 0) {
                dev->state = DEVICE_STATE_ACTIVE;
                kobject_uevent(&dev->kobj, KOBJ_BIND);
                count++;
            } else {
                dev->driver = NULL;
            }
        }
    }
    
    printk("bus: 驱动 '%s' 绑定了 %d 个设备\n", drv->name, count);
    return count;
}

// ============================================================================
// 设备电源管理
// ============================================================================

// 设备电源管理操作
const struct dev_pm_ops *device_pm_ops(struct device *dev) {
    if (!dev) return NULL;
    
    if (dev->driver && dev->driver->pm) {
        return dev->driver->pm;
    }
    
    if (dev->bus && dev->bus->pm) {
        return dev->bus->pm;
    }
    
    if (dev->class && dev->class->pm) {
        return dev->class->pm;
    }
    
    return NULL;
}

// 设备挂起
int device_suspend(struct device *dev, pm_message_t state) {
    if (!dev) return -EINVAL;
    
    const struct dev_pm_ops *pm = device_pm_ops(dev);
    int ret = 0;
    
    if (dev->class && dev->class->suspend) {
        ret = dev->class->suspend(dev, state);
        if (ret) goto err;
    }
    
    if (dev->bus && dev->bus->suspend) {
        ret = dev->bus->suspend(dev, state);
        if (ret) goto err;
    }
    
    if (pm && pm->suspend) {
        ret = pm->suspend(dev);
        if (ret) goto err;
    }
    
    dev->state = DEVICE_STATE_SUSPENDED;
    kobject_uevent(&dev->kobj, KOBJ_OFFLINE);
    
    printk("pm: 设备 '%s' 挂起\n", dev->init_name);
    return 0;
    
err:
    printk("pm: 设备 '%s' 挂起失败: %d\n", dev->init_name, ret);
    return ret;
}

// 设备恢复
int device_resume(struct device *dev) {
    if (!dev) return -EINVAL;
    
    const struct dev_pm_ops *pm = device_pm_ops(dev);
    int ret = 0;
    
    if (pm && pm->resume) {
        ret = pm->resume(dev);
        if (ret) goto err;
    }
    
    if (dev->bus && dev->bus->resume) {
        ret = dev->bus->resume(dev);
        if (ret) goto err;
    }
    
    if (dev->class && dev->class->resume) {
        ret = dev->class->resume(dev);
        if (ret) goto err;
    }
    
    dev->state = DEVICE_STATE_ACTIVE;
    kobject_uevent(&dev->kobj, KOBJ_ONLINE);
    
    printk("pm: 设备 '%s' 恢复\n", dev->init_name);
    return 0;
    
err:
    printk("pm: 设备 '%s' 恢复失败: %d\n", dev->init_name, ret);
    return ret;
}

// 系统挂起
int device_suspend_all(pm_message_t state) {
    struct device *dev;
    int ret = 0;
    
    printk("pm: 开始系统挂起...\n");
    
    list_for_each_entry(dev, &device_list, p->knode_device) {
        if (dev->state == DEVICE_STATE_ACTIVE) {
            ret = device_suspend(dev, state);
            if (ret) {
                printk("pm: 设备 '%s' 挂起失败，中止\n", dev->init_name);
                return ret;
            }
        }
    }
    
    printk("pm: 系统挂起完成\n");
    return 0;
}

// 系统恢复
int device_resume_all(void) {
    struct device *dev;
    int ret = 0;
    
    printk("pm: 开始系统恢复...\n");
    
    list_for_each_entry(dev, &device_list, p->knode_device) {
        if (dev->state == DEVICE_STATE_SUSPENDED) {
            ret = device_resume(dev);
            if (ret) {
                printk("pm: 设备 '%s' 恢复失败\n", dev->init_name);
                // 单设备失败不中止
            }
        }
    }
    
    printk("pm: 系统恢复完成\n");
    return 0;
}

// ============================================================================
// 设备 DMA 内存管理
// ============================================================================

// DMA池
struct dma_pool {
    char name[32];
    size_t size;
    size_t align;
    size_t boundary;
    struct device *dev;
    struct list_head chunks;
    spinlock_t lock;
};

// 创建DMA池
struct dma_pool *dma_pool_create(const char *name, struct device *dev,
                                 size_t size, size_t align, size_t boundary) {
    struct dma_pool *pool = kcalloc(1, sizeof(*pool), GFP_KERNEL);
    if (!pool) return NULL;
    
    strncpy(pool->name, name, sizeof(pool->name) - 1);
    pool->dev = dev;
    pool->size = size;
    pool->align = align;
    pool->boundary = boundary;
    INIT_LIST_HEAD(&pool->chunks);
    spin_lock_init(&pool->lock);
    
    printk("dma: 创建池 '%s' size=%zu align=%zu\n", name, size, align);
    return pool;
}

// 销毁DMA池
void dma_pool_destroy(struct dma_pool *pool) {
    if (!pool) return;
    
    // 简化：未遍历释放块
    
    printk("dma: 销毁池 '%s'\n", pool->name);
    kfree(pool);
}

// 从DMA池分配
void *dma_pool_alloc(struct dma_pool *pool, gfp_t mem_flags, dma_addr_t *handle) {
    if (!pool) return NULL;
    
    // 简化：直接分配
    void *vaddr = aligned_alloc(pool->align, pool->size);
    if (!vaddr) return NULL;
    
    // 简化：物理=虚拟（恒等映射前提）
    if (handle) *handle = (dma_addr_t)AURA_DMA(vaddr);
    
    return vaddr;
}

// 释放到DMA池
void dma_pool_free(struct dma_pool *pool, void *vaddr, dma_addr_t dma) {
    if (!pool || !vaddr) return;
    
    kfree(vaddr);
}

// 分配一致性DMA内存
void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle,
                         gfp_t gfp) {
    if (!dev) return NULL;
    
    u64 mask = dev->coherent_dma_mask;
    if (mask == 0) mask = DMA_BIT_MASK(32);
    
    size_t align = sizeof(void *);
    if (size > PAGE_SIZE) align = PAGE_SIZE;
    
    void *vaddr = aligned_alloc(align, size);
    if (!vaddr) return NULL;
    
    memset(vaddr, 0, size);
    
    // 简化：设备可见地址必须是物理地址
    dma_addr_t dma_addr = (dma_addr_t)AURA_DMA(vaddr);
    
    // 地址超出掩码则放弃
    if ((dma_addr & ~mask) != 0) {
        kfree(vaddr);
        return NULL;
    }
    
    if (dma_handle) *dma_handle = dma_addr;
    
    return vaddr;
}

// 释放一致性DMA内存
void dma_free_coherent(struct device *dev, size_t size, void *vaddr,
                       dma_addr_t dma_handle) {
    if (!vaddr) return;
    
    kfree(vaddr);
}

// 设置DMA掩码
int dma_set_mask(struct device *dev, u64 mask) {
    if (!dev) return -EINVAL;
    
    dev->dma_mask = mask;
    printk("dma: 设置DMA掩码 0x%llx\n", mask);
    return 0;
}

// 设置一致性DMA掩码
int dma_set_coherent_mask(struct device *dev, u64 mask) {
    if (!dev) return -EINVAL;
    
    dev->coherent_dma_mask = mask;
    printk("dma: 设置一致性DMA掩码 0x%llx\n", mask);
    return 0;
}

// ============================================================================
// 设备中断线程化
// ============================================================================

// 中断线程处理函数
static void irq_thread_fn(void *data) {
    struct irqaction *action = data;
    
    while (1) {
        // 简化：无条件变量，未真正等待
        
        if (action->thread_fn) {
            irqreturn_t ret = action->thread_fn(action->irq, action->dev_id);
            
            if (ret == IRQ_WAKE_THREAD) {
                }
        }
        
        if (action->thread_flags & IRQTF_STOP) {
            break;
        }
    }
}

// 设置中断线程化
int irq_set_threaded(int irq, irq_handler_t thread_fn) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc) return -EINVAL;
    
    struct irqaction *action = desc->action;
    if (!action) return -EINVAL;
    
    action->thread_fn = thread_fn;
    
    // 简化：未创建内核线程
    
    printk("irq: 设置中断 %d 线程化\n", irq);
    return 0;
}

// 启用中断线程
int irq_thread_enable(int irq) {
    struct irq_desc *desc = irq_to_desc(irq);
    if (!desc || !desc->action || !desc->action->thread) return -EINVAL;
    
    
    printk("irq: 启用中断 %d 线程\n", irq);
    return 0;
}

// ============================================================================
// 设备调试和追踪
// ============================================================================

// 设备调试级别
static int device_debug_level = 1;

// 设置设备调试级别
void device_set_debug_level(int level) {
    device_debug_level = level;
    printk("device: 调试级别设置为 %d\n", level);
}

// 设备调试打印
void device_dbg(struct device *dev, const char *fmt, ...) {
    if (device_debug_level < 2) return;
    
    va_list args;
    va_start(args, fmt);
    printk("[DEVICE_DBG] %s: ", dev ? dev->init_name : "?");
    vprintf(fmt, args);
    va_end(args);
}

void device_info(struct device *dev, const char *fmt, ...) {
    if (device_debug_level < 1) return;
    
    va_list args;
    va_start(args, fmt);
    printk("[DEVICE] %s: ", dev ? dev->init_name : "?");
    vprintf(fmt, args);
    va_end(args);
}

void device_err(struct device *dev, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    printk("[DEVICE_ERR] %s: ", dev ? dev->init_name : "?");
    vprintf(fmt, args);
    va_end(args);
}

// 打印设备树
void device_print_tree(void) {
    printk("设备树:\n");
    printk("%-20s %-10s %-15s %-10s\n", "名称", "状态", "总线", "驱动");
    printk("--------------------------------------------------------\n");
    
    struct device *dev;
    list_for_each_entry(dev, &device_list, p->knode_device) {
        const char *state_str = "未知";
        switch (dev->state) {
            case DEVICE_STATE_UNINITIALIZED: state_str = "未初始化"; break;
            case DEVICE_STATE_INITIALIZED:   state_str = "已初始化"; break;
            case DEVICE_STATE_ACTIVE:        state_str = "活动"; break;
            case DEVICE_STATE_SUSPENDED:     state_str = "挂起"; break;
            case DEVICE_STATE_OFFLINE:       state_str = "离线"; break;
        }
        
        printk("%-20s %-10s %-15s %-10s\n",
               dev->init_name,
               state_str,
               dev->bus ? dev->bus->name : "无",
               dev->driver ? dev->driver->name : "无");
    }
}

// 打印设备统计
void device_print_stats(void) {
    int total = 0, active = 0, suspended = 0, bound = 0;
    
    struct device *dev;
    list_for_each_entry(dev, &device_list, p->knode_device) {
        total++;
        if (dev->state == DEVICE_STATE_ACTIVE) active++;
        if (dev->state == DEVICE_STATE_SUSPENDED) suspended++;
        if (dev->driver) bound++;
    }
    
    printk("设备统计:\n");
    printk("  总数: %d\n", total);
    printk("  活动: %d\n", active);
    printk("  挂起: %d\n", suspended);
    printk("  已绑定驱动: %d\n", bound);
    printk("  未绑定驱动: %d\n", total - bound);
}

// ============================================================================
// 驱动核心初始化与清理
// ============================================================================

// ============================================================================
// 字符设备完整实现
// ============================================================================

#define MAX_CHRDEV 256

static struct char_device_struct {
    struct char_device_struct *next;
    unsigned int major;
    unsigned int baseminor;
    int minorct;
    const char *name;
    struct cdev *cdev;
} *chrdevs[MAX_CHRDEV];

// 注册字符设备
int register_chrdev(unsigned int major, const char *name,
                    const struct file_operations *fops) {
    struct char_device_struct *cd;
    
    cd = kcalloc(1, sizeof(*cd), GFP_KERNEL);
    if (!cd) return -ENOMEM;
    
    /* 【稳定性】主设备号由调用方给: 越界会写穿 chrdevs[] 这个全局指针数组,
       踩坏相邻静态对象, 而且崩点离现场极远。这里先守界。
       name 也判空: strdup 失败后 unregister 里的 strcmp(NULL,...) 会直接崩。 */
    if (major >= MAX_CHRDEV) { kfree(cd); return -EINVAL; }
    cd->major = major;
    cd->name = strdup(name);
    if (!cd->name) { kfree(cd); return -ENOMEM; }
    cd->minorct = 256;
    
    if (major == 0) {
        /* 槽位 0 是合法主设备号：不能拿 major==0 当“没找到”的哨兵，
           否则首次动态分配（槽位 0 恰空闲）必然被判 -EBUSY。 */
        int found = 0;
        for (int i = 0; i < MAX_CHRDEV; i++) {
            if (!chrdevs[i]) {
                major = i;
                found = 1;
                break;
            }
        }
        if (!found) {
            kfree((void *)cd->name);
            kfree(cd);
            return -EBUSY;
        }
    }
    
    cd->major = major;
    cd->next = chrdevs[major];
    chrdevs[major] = cd;
    
    printk("chardev: 注册字符设备 %s (主设备号 %d)\n", name, major);
    return major;
}

// 注销字符设备
void unregister_chrdev(unsigned int major, const char *name) {
    struct char_device_struct **p, *cd;
    if (major >= MAX_CHRDEV) return;   /* 越界主设备号: 同注册侧守界 */
    
    for (p = &chrdevs[major]; *p; p = &(*p)->next) {
        cd = *p;
        if (strcmp(cd->name, name) == 0) {
            *p = cd->next;
            kfree((void *)cd->name);
            kfree(cd);
            printk("chardev: 注销字符设备 %s (主设备号 %d)\n", name, major);
            return;
        }
    }
}

// 初始化cdev
void cdev_init(struct cdev *cdev, const struct file_operations *fops) {
    memset(cdev, 0, sizeof(*cdev));
    cdev->ops = fops;
    kobject_init(&cdev->kobj, NULL);
}

// 添加cdev
int cdev_add(struct cdev *p, dev_t dev, unsigned int count) {
    p->dev = dev;
    p->count = count;
    
    // 创建设备节点
    struct device *device = kcalloc(1, sizeof(*device), GFP_KERNEL);
    if (!device) return -ENOMEM;
    
    snprintf(device->init_name, sizeof(device->init_name), 
             "chardev_%d_%d", MAJOR(dev), MINOR(dev));
    device->devt = dev;
    device->class = NULL;
    
    device_register(device);
    
    printk("chardev: 添加cdev %d:%d (数量 %d)\n", MAJOR(dev), MINOR(dev), count);
    return 0;
}

// 删除cdev
void cdev_del(struct cdev *p) {
    if (!p) return;
    
    kobject_del(&p->kobj);
    printk("chardev: 删除cdev %d:%d\n", MAJOR(p->dev), MINOR(p->dev));
}

// ============================================================================
// 块设备完整实现
// ============================================================================

#define MAX_BLKDEV 256

static struct block_device_struct {
    struct block_device_struct *next;
    unsigned int major;
    const char *name;
    struct gendisk *gd;
} *blkdevs[MAX_BLKDEV];

// 分配gendisk
struct gendisk *alloc_disk(int minors) {
    if (minors < 1) return NULL;
    struct gendisk *disk = kcalloc(1, sizeof(*disk), GFP_KERNEL);
    if (!disk) return NULL;
    
    disk->minors = minors;
    disk->part_tbl = kcalloc(1, sizeof(struct disk_part_tbl), GFP_KERNEL);
    if (!disk->part_tbl) {
        kfree(disk);
        return NULL;
    }
    
    disk->part_tbl->len = 1;
    disk->part_tbl->part = kcalloc(minors, sizeof(struct hd_struct *), GFP_KERNEL);
    if (!disk->part_tbl->part) {
        kfree(disk->part_tbl);
        kfree(disk);
        return NULL;
    }
    
    /* len=1 声明 part[0] 有效：必须真正分配，del_gendisk 也按 part[i] 释放。 */
    disk->part_tbl->part[0] = kcalloc(1, sizeof(struct hd_struct), GFP_KERNEL);
    if (!disk->part_tbl->part[0]) {
        kfree(disk->part_tbl->part);
        kfree(disk->part_tbl);
        kfree(disk);
        return NULL;
    }
    INIT_LIST_HEAD(&disk->part_tbl->part[0]->rcu_head);
    
    printk("block: 分配gendisk ( minors=%d )\n", minors);
    return disk;
}

// 释放gendisk
void del_gendisk(struct gendisk *disk) {
    if (!disk) return;
    
    /* add_disk 把 bd 挂进了 blkdevs[disk->major]：只释放 disk 会让表里永久留着
       指向已释放 gendisk 的节点（bd->name 也一并泄漏），按主设备号查表即 UAF。 */
    if ((unsigned int)disk->major < MAX_BLKDEV) {
        struct block_device_struct **pp = &blkdevs[disk->major];
        while (*pp) {
            struct block_device_struct *bd = *pp;
            if (bd->gd == disk) {
                *pp = bd->next;
                kfree((void *)bd->name);
                kfree(bd);
                break;
            }
            pp = &bd->next;
        }
    }
    
    if (disk->part_tbl) {
        for (int i = 0; i < disk->minors; i++) {
            if (disk->part_tbl->part[i]) {
                kfree(disk->part_tbl->part[i]);
            }
        }
        kfree(disk->part_tbl->part);
        kfree(disk->part_tbl);
    }
    
    printk("block: 删除gendisk %s\n", disk->disk_name);
    kfree(disk);
}

// 添加磁盘
void add_disk(struct gendisk *disk) {
    if (!disk) return;
    
    /* 主设备号由驱动任意填写：越界会写穿 blkdevs[] 这个全局指针数组，
       静默破坏相邻静态对象，崩点离现场极远。此处先守界再分配。 */
    if ((unsigned int)disk->major >= MAX_BLKDEV) {
        printk("block: 拒绝添加磁盘 %s（主设备号 %d 越界）\n", disk->disk_name, disk->major);
        return;
    }
    
    struct block_device_struct *bd = kcalloc(1, sizeof(*bd), GFP_KERNEL);
    if (!bd) return;
    
    bd->major = disk->major;
    bd->name = strdup(disk->disk_name);
    bd->gd = disk;
    bd->next = blkdevs[disk->major];
    blkdevs[disk->major] = bd;
    
    struct device *dev = kcalloc(1, sizeof(*dev), GFP_KERNEL);
    if (dev) {
        strncpy(dev->init_name, disk->disk_name, sizeof(dev->init_name) - 1);
        dev->devt = MKDEV(disk->major, 0);
        device_register(dev);
    }
    
    printk("block: 添加磁盘 %s (主设备号 %d)\n", disk->disk_name, disk->major);
}

// 设置只读
void set_device_ro(struct block_device *bdev, int flag) {
    if (bdev) {
        bdev->bd_read_only = flag;
    }
}

// 设置逻辑块大小
void blk_queue_logical_block_size(struct request_queue *q, unsigned short size) {
    if (q) {
        q->limits.logical_block_size = size;
    }
}

// 设置最大硬件扇区
void blk_queue_max_hw_sectors(struct request_queue *q, unsigned int max_hw_sectors) {
    if (q) {
        q->limits.max_hw_sectors = max_hw_sectors;
    }
}

// ============================================================================
// 网络设备完整实现
// ============================================================================

#define MAX_NETDEVS 256

struct net_device *netdev_list[MAX_NETDEVS];
int netdev_count = 0;
static spinlock_t netdev_lock;

// 分配网络设备
struct net_device *alloc_netdev(int sizeof_priv, const char *name,
                                unsigned char name_assign_type,
                                void (*setup)(struct net_device *)) {
    struct net_device *dev = kcalloc(1, sizeof(*dev)+ sizeof_priv, GFP_KERNEL);
    if (!dev) return NULL;
    
    strncpy(dev->name, name, sizeof(dev->name) - 1);
    dev->name_assign_type = name_assign_type;
    
    dev->stats = (struct net_device_stats) {0};
    
    dev->state = 0;
    

    if (setup) {
        setup(dev);
    }
    
    printk("netdev: 分配网络设备 '%s'\n", name);
    return dev;
}

// 释放网络设备
void free_netdev(struct net_device *dev) {
    if (!dev) return;
    
    printk("netdev: 释放网络设备 '%s'\n", dev->name);
    
    if (dev->priv_destructor) {
        dev->priv_destructor(dev);
    }
    
    kfree(dev);
}

// 注册网络设备
void register_netdev(struct net_device *dev) {
    if (!dev) return;
    
    spin_lock(&netdev_lock);
    if (netdev_count >= MAX_NETDEVS) {
        spin_unlock(&netdev_lock);
        printk("netdev: 网络设备表已满\n");
        return;
    }
    
    netdev_list[netdev_count++] = dev;
    spin_unlock(&netdev_lock);
    
    struct device *device = kcalloc(1, sizeof(*device), GFP_KERNEL);
    if (device) {
        strncpy(device->init_name, dev->name, sizeof(device->init_name) - 1);
        device_register(device);
    }
    
    // ndo_init 回调
    if (dev->netdev_ops && dev->netdev_ops->ndo_init) {
        dev->netdev_ops->ndo_init(dev);
    }
    
    printk("netdev: 注册网络设备 '%s'\n", dev->name);
}

// 注销网络设备
void unregister_netdev(struct net_device *dev) {
    if (!dev) return;
    
    // ndo_uninit 回调
    if (dev->netdev_ops && dev->netdev_ops->ndo_uninit) {
        dev->netdev_ops->ndo_uninit(dev);
    }
    
    spin_lock(&netdev_lock);
    for (int i = 0; i < netdev_count; i++) {
        if (netdev_list[i] == dev) {
            netdev_list[i] = netdev_list[--netdev_count];
            break;
        }
    }
    spin_unlock(&netdev_lock);
    
    printk("netdev: 注销网络设备 '%s'\n", dev->name);
}

// 启动发送队列
void netif_start_queue(struct net_device *dev) {
    if (dev) {
        clear_bit(__LINK_STATE_XOFF, &dev->state);
    }
}

// 停止发送队列
void netif_stop_queue(struct net_device *dev) {
    if (dev) {
        set_bit(__LINK_STATE_XOFF, &dev->state);
    }
}

// 唤醒发送队列
void netif_wake_queue(struct net_device *dev) {
    if (dev) {
        clear_bit(__LINK_STATE_XOFF, &dev->state);
    }
}

// 接收数据包（网卡 → 网络协议栈模块 协议栈）
extern void netif_receive_packet(struct sk_buff *skb);
void netif_receive_skb(struct sk_buff *skb) {
    if (!skb) return;
    
    // 交 网络协议栈模块 协议栈；原"直接释放"使协议栈收不到包
    netif_receive_packet(skb);
}

// 发送数据包（协议栈 → e1000e）
/* 所有权契约：xmit 消费 skb，调用方交包后不再持有。
   原各返回路径均不释放 → 每包泄漏一个 sk_buff；现发送后立即 kfree_skb。 */
int aura_net_xmit(struct sk_buff *skb, struct net_device *dev) {
    (void)dev;
    if (!skb) return -1;
    extern void net_stats_bump(uint32_t kind);
    net_stats_bump(2);   /* tx */
    extern int e1000e_tx_packet(const void *buf, uint16_t len);
    extern int virtio_net_tx_packet(const void *buf, uint16_t len);
    extern int virtio_net_ready(void);
    /* 报文长度 = 已用数据长度 + 头部保留区；以太网最小帧 60 字节 */
    int total = skb->len + (int)(skb->data - skb->head);
    if (total < 60) total = 60;
    /* 网卡后端二选一：虚拟机里 virtio-net 已就绪时优先它（半虚拟化），
       否则走 e1000e。两者互斥就绪，不会重复发送。 */
    int rc = virtio_net_ready() ? virtio_net_tx_packet(skb->head, (uint16_t)total)
                                : e1000e_tx_packet(skb->head, (uint16_t)total);
    kfree_skb(skb);      /* 无论发送成功与否，本函数已消费该 skb */
    return rc;
}

// 送入接收路径
int netif_rx(struct sk_buff *skb) {
    if (!skb) return -ENOMEM;
    
    // 转交协议栈
    netif_receive_skb(skb);
    return 0;
}

// 分配sk_buff
struct sk_buff *alloc_skb(unsigned int size, gfp_t priority) {
    struct sk_buff *skb = kmalloc(sizeof(*skb) + size, priority);
    if (!skb) return NULL;
    
    memset(skb, 0, sizeof(*skb));
    skb->head = (unsigned char *)(skb + 1);
    skb->data = skb->head;
    skb->tail = skb->data;
    skb->end = skb->head + size;
    skb->len = 0;
    skb->truesize = sizeof(*skb) + size;
    
    return skb;
}

// 释放sk_buff
void kfree_skb(struct sk_buff *skb) {
    if (skb) {
        kfree(skb);
    }
}

// 预留头部空间
void skb_reserve(struct sk_buff *skb, int len) {
    if (skb) {
        skb->data += len;
        skb->tail += len;
    }
}

// 添加数据到尾部
unsigned char *skb_put(struct sk_buff *skb, unsigned int len) {
    /* 不比较 end 就加长，等于把写指针直接送出 kmalloc 块：构造报文即可堆溢出。 */
    if (!skb || skb->tail > skb->end) return NULL;
    if (len > (unsigned int)(skb->end - skb->tail)) return NULL;
    unsigned char *tmp = skb->tail;
    skb->tail += len;
    skb->len += len;
    return tmp;
}

// 添加数据到头部
unsigned char *skb_push(struct sk_buff *skb, unsigned int len) {
    /* 同 skb_put：头插越过 head 就是往缓冲区之前的堆元数据里写。 */
    if (!skb || skb->data < skb->head) return NULL;
    if (len > (unsigned int)(skb->data - skb->head)) return NULL;
    skb->data -= len;
    skb->len += len;
    return skb->data;
}

// 移除头部数据
unsigned char *skb_pull(struct sk_buff *skb, unsigned int len) {
    /* len > skb->len 时 skb->len -= len 会无符号回绕成巨值，
       后续按这个 len 的读取全部越界，故先拒。 */
    if (!skb || len > skb->len) return NULL;
    skb->data += len;
    skb->len -= len;
    return skb->data;
}

// ============================================================================
// 驱动模块初始化和清理
// ============================================================================

// 驱动核心初始化
int __init driver_core_init(void) {
    
    // 链表
    INIT_LIST_HEAD(&device_list);
    INIT_LIST_HEAD(&driver_list);
    INIT_LIST_HEAD(&bus_list);
    
    // 锁
    spin_lock_init(&class_lock);
    spin_lock_init(&netdev_lock);
    
    // sysfs
    sysfs_init();
    
    // 示例驱动
    pci_register_driver(&示例_pci_driver);
    平台_驱动注册(&示例_平台_driver);
    return 0;
}

// 驱动核心清理
void __exit driver_core_exit(void) {
    
    平台_驱动注销(&示例_平台_driver);
    pci_unregister_driver(&示例_pci_driver);
}

/* ==================== 驱动自注册（微内核化） ====================
   内置驱动表是"管理器点名驱动"：8 个 init 函数硬编码在里面，链接期就把
   管理器和驱动绑死了。这里开一条运行时登记通道：驱动自己注册自己的
   初始化函数，管理器只按登记表探测，不认名字。
   注意：目前内置表仍保留（保证探测顺序与既有行为不变），运行时登记项
   排在内置项之后执行。迁移方式：把内置表里某一行删掉，让该驱动在
   自身模块注册时调用 驱动_自注册 即可。 */
#define 驱动_运行时上限 16

typedef struct {
    const char *名字;
    int       (*初始化)(void);
    uint32_t   类别;
    uint32_t   优先级;
    int        延迟;
} 运行时驱动;

static 运行时驱动 g_运行时驱动[驱动_运行时上限];
static uint32_t    g_运行时驱动数;

int 驱动_自注册(const char *名字, int (*初始化)(void), uint32_t 类别, uint32_t 优先级, int 延迟)
{
    if (!初始化 || g_运行时驱动数 >= 驱动_运行时上限) return -1;
    g_运行时驱动[g_运行时驱动数].名字   = 名字;
    g_运行时驱动[g_运行时驱动数].初始化 = 初始化;
    g_运行时驱动[g_运行时驱动数].类别   = 类别;
    g_运行时驱动[g_运行时驱动数].优先级 = 优先级;
    g_运行时驱动[g_运行时驱动数].延迟   = 延迟;
    g_运行时驱动数++;
    return 0;
}

uint32_t 驱动_运行时数量(void) { return g_运行时驱动数; }

/* 执行运行时登记的驱动（由驱动初始化流程在内置表之后调用）。 */


/* 运行"延迟自注册"的驱动：由 aura_drivers_init_deferred 在界面就绪后调用。 */
int 驱动_执行运行时延迟登记(void)
{
    int 失败 = 0;
    for (uint32_t i = 0; i < g_运行时驱动数; i++) {
        if (!g_运行时驱动[i].延迟) continue;
        int r = g_运行时驱动[i].初始化 ? g_运行时驱动[i].初始化() : -1;
        if (r != 0) 失败++;
    }
    return 失败;
}

int 驱动_执行运行时登记(void)
{
    int 失败 = 0, 成功 = 0;
    if (g_运行时驱动数)
        printk("驱动管理: 自注册驱动 %u 个\n", (unsigned)g_运行时驱动数);
    for (uint32_t i = 0; i < g_运行时驱动数; i++) {
        if (g_运行时驱动[i].延迟) continue;      /* 延迟项由界面就绪后的补齐 */
        printk("  [驱动] %s (自注册) ... ", g_运行时驱动[i].名字 ? g_运行时驱动[i].名字 : "?");
        int r = g_运行时驱动[i].初始化 ? g_运行时驱动[i].初始化() : -1;
        if (r == 0) { printk("OK\n"); 成功++; }
        else { printk("失败 (可选)\n"); 失败++; }
    }
    if (g_运行时驱动数)
        printk("驱动管理: 自注册完成 - 成功:%d 失败:%d\n", 成功, 失败);
    return 失败;
}

/* ==================== 模块总线注册 ==================== */
#include "模块总线.h"

static long 驱动_方法_注册(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    if (!参 || 参长 < sizeof(驱动_注册请求) || !返 || 返长 < sizeof(驱动_应答))
        return 总线_错_参数;
    驱动_注册请求 *问 = (驱动_注册请求 *)参;
    ((驱动_应答 *)返)->结果 =
        驱动_自注册(问->名字, (int (*)(void))(uintptr_t)问->初始化函数,
                    问->类别, 问->优先级, (int)问->延迟);
    return 总线_成功;
}

static long 驱动_方法_数量(void *参, uint32_t 参长, void *返, uint32_t 返长)
{
    (void)参; (void)参长;
    if (!返 || 返长 < sizeof(uint32_t)) return 总线_错_参数;
    *(uint32_t *)返 = 驱动_运行时数量();
    return 总线_成功;
}

static const 模块方法表项 驱动_方法表[] = {
    { 驱动方法_注册, 0, "注册驱动", 驱动_方法_注册 },
    { 驱动方法_数量, 0, "运行数量", 驱动_方法_数量 },
};

static const 模块服务描述 驱动_服务描述 = {
    0x0500u, "驱动接口与管理", 驱动_方法表,
    (uint32_t)(sizeof(驱动_方法表)/sizeof(驱动_方法表[0]))
};

int 驱动管理模块注册总线(void) { return 模块总线_注册(&驱动_服务描述); }

