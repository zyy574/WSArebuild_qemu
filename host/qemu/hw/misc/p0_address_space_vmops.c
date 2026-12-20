/*
 * P0 P3: aemu 地址空间设备用到的 QEMU 侧内存操作（C 实现部分）。
 * 官方对应 emu fork 的 android-qemu2-glue/qemu-setup.cpp 里
 * qemu_user_backed_ram_map()/qemu_user_backed_ram_unmap() 与
 * qemu_physical_memory_get_addr()；emu fork 用 "user-backed RAM" 把宿主内存
 * 直接挂进 guest 物理地址空间，QEMU 11 无该原语，用 RAM 区域 + 子区域叠加
 * 实现同一效果（语义等价：guest 访问该 gpa 即访问同一块宿主内存）。
 */
#include "qemu/osdep.h"

#include "qemu/main-loop.h"
#include "system/address-spaces.h"
#include "system/memory.h"

struct p0_user_backed_entry {
    uint64_t gpa;
    uint64_t size;
    void *hva;
    MemoryRegion *mr;
    QTAILQ_ENTRY(p0_user_backed_entry) entry;
};

static QTAILQ_HEAD(, p0_user_backed_entry) p0_user_backed_list =
    QTAILQ_HEAD_INITIALIZER(p0_user_backed_list);
static QemuMutex p0_user_backed_lock;
static bool p0_user_backed_lock_inited;

void p0_address_space_vmops_init(void)
{
    if (!p0_user_backed_lock_inited) {
        qemu_mutex_init(&p0_user_backed_lock);
        p0_user_backed_lock_inited = true;
    }
}

/* gpa -> 宿主指针（官方 physicalMemoryGetAddr） */
void *p0_physical_memory_get_addr(uint64_t gpa)
{
    if (getenv("P0_AS_LOG")) {
        fprintf(stderr, "[p0-as] physicalMemoryGetAddr gpa=0x%llx\n",
                (unsigned long long)gpa);
        fflush(stderr);
    }
    MemoryRegion *mr;
    hwaddr xlat = gpa;
    hwaddr len = 1;
    MemTxAttrs attrs = MEMTXATTRS_UNSPECIFIED;
    void *host;

    mr = address_space_translate(&address_space_memory, gpa, &xlat, &len,
                                 false, attrs);
    if (!mr || !memory_region_is_ram(mr)) {
        return NULL;
    }
    host = memory_region_get_ram_ptr(mr);
    if (!host) {
        return NULL;
    }
    return (void *)((uint8_t *)host + xlat);
}

/* 把一段宿主内存挂进 guest 物理地址空间（官方 mapUserBackedRam） */
void p0_map_user_backed_ram(uint64_t gpa, void *hva, uint64_t size)
{
    struct p0_user_backed_entry *e = g_new0(struct p0_user_backed_entry, 1);
    bool need_bql = !qemu_in_main_thread();

    e->gpa = gpa;
    e->size = size;
    e->hva = hva;
    e->mr = g_new0(MemoryRegion, 1);
    /* gfxstream Vulkan 的回调线程不持有 BQL；memory_region_init_ram_ptr 会
     * 触发 RAMBlock notifier → blk_register_buf，必须持 BQL 才能过
     * GLOBAL_STATE_CODE() 检查并安全访问全局内存拓扑。 */
    if (need_bql) {
        bql_lock();
    }
    memory_region_init_ram_ptr(e->mr, NULL, "p0-user-backed", size, hva);
    memory_region_add_subregion_overlap(get_system_memory(), gpa, e->mr, 1);
    if (need_bql) {
        bql_unlock();
    }

    qemu_mutex_lock(&p0_user_backed_lock);
    QTAILQ_INSERT_TAIL(&p0_user_backed_list, e, entry);
    qemu_mutex_unlock(&p0_user_backed_lock);

    fprintf(stderr, "[p0-as] map user backed ram gpa=0x%llx size=0x%llx hva=%p\n",
            (unsigned long long)gpa, (unsigned long long)size, hva);
}

void p0_unmap_user_backed_ram(uint64_t gpa, uint64_t size)
{
    struct p0_user_backed_entry *e = NULL;
    struct p0_user_backed_entry *it;

    qemu_mutex_lock(&p0_user_backed_lock);
    QTAILQ_FOREACH(it, &p0_user_backed_list, entry) {
        if (it->gpa == gpa && it->size == size) {
            e = it;
            QTAILQ_REMOVE(&p0_user_backed_list, it, entry);
            break;
        }
    }
    qemu_mutex_unlock(&p0_user_backed_lock);

    if (!e) {
        fprintf(stderr,
                "[p0-as] unmap user backed ram gpa=0x%llx size=0x%llx: not found\n",
                (unsigned long long)gpa, (unsigned long long)size);
        return;
    }

    {
        bool need_bql = !qemu_in_main_thread();
        if (need_bql) {
            bql_lock();
        }
        memory_region_del_subregion(get_system_memory(), e->mr);
        object_unparent(OBJECT(e->mr));
        if (need_bql) {
            bql_unlock();
        }
    }
    g_free(e);
    fprintf(stderr, "[p0-as] unmap user backed ram gpa=0x%llx size=0x%llx\n",
            (unsigned long long)gpa, (unsigned long long)size);
}
