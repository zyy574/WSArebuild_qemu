/*
 * goldfish_pstore — 官方 hw/misc/goldfish_pstore.c 的移植版（QEMU 11 / MSVC）
 *
 * 语义与官方一致：
 *   - realize 时在 addr 留出 size 字节 RAM，并从 file 读入上一次的内容；
 *   - unrealize（即关闭虚拟机）时把内容写回 file。
 * 与官方的唯一差别是文件读写不用 QEMUFile（新版 QEMU 已删 qemu_fopen_channel_input/output），
 * 改用 stdio 直接在 RAM 指针上读写。
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "hw/core/qdev-properties.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/misc/goldfish_pstore.h"
#include "system/memory.h"
#include "system/address-spaces.h"

#define GOLDFISH_PSTORE(obj) OBJECT_CHECK(goldfish_pstore, (obj), TYPE_GOLDFISH_PSTORE)

typedef struct goldfish_pstore {
    DeviceState parent;
    MemoryRegion memory;
    uint64_t size;
    hwaddr addr;
    char *fname;
} goldfish_pstore;

static const Property goldfish_pstore_properties[] = {
    DEFINE_PROP_UINT64(GOLDFISH_PSTORE_ADDR_PROP, goldfish_pstore, addr, 0),
    DEFINE_PROP_SIZE(GOLDFISH_PSTORE_SIZE_PROP, goldfish_pstore, size, 0),
    DEFINE_PROP_STRING(GOLDFISH_PSTORE_FILE_PROP, goldfish_pstore, fname),
};

/* pstore 是 best-effort：出错只在 tracing 打开时打印，避免每次启动都刷警告 */
static void pstore_report(const char *what, const char *fname)
{
    if (qemu_loglevel_mask(LOG_TRACE)) {
        error_report("goldfish_pstore: %s failed for %s", what, fname);
    }
}

static void goldfish_pstore_save_restore(goldfish_pstore *store, bool write)
{
    FILE *f;
    uint8_t *ram;

    if (!store->fname) {
        pstore_report("no storage file specified", "<none>");
        return;
    }
    ram = (uint8_t *)memory_region_get_ram_ptr(&store->memory);

    f = fopen(store->fname, write ? "wb" : "rb");
    if (!f) {
        pstore_report(write ? "open-for-write" : "open-for-read", store->fname);
        return;
    }
    if (write) {
        fwrite(ram, 1, memory_region_size(&store->memory), f);
    } else {
        fread(ram, 1, memory_region_size(&store->memory), f);
    }
    fclose(f);
}

static void goldfish_pstore_realize(DeviceState *dev, Error **errp)
{
    goldfish_pstore *s = GOLDFISH_PSTORE(dev);
    Error *local_err = NULL;

    memory_region_init_ram(&s->memory, OBJECT(s),
                                     GOLDFISH_PSTORE_DEV_ID, s->size, &local_err);
    if (local_err) {
        error_propagate(errp, local_err);
        return;
    }
    memory_region_add_subregion(get_system_memory(), s->addr, &s->memory);
    goldfish_pstore_save_restore(s, false);
}

static void goldfish_pstore_unrealize(DeviceState *dev)
{
    goldfish_pstore *s = GOLDFISH_PSTORE(dev);
    goldfish_pstore_save_restore(s, true);
}

/* 官方在 instance_init 里写 parent.id = "goldfish_pstore"；QEMU 11 的 qdev-monitor
 * 里有 assert(!dev->id && !dev->realized)，realize 前改 id 会直接 abort，
 * 因此这里不再改写 id（设备名/DT 名不受影响，pstore 只是预留 RAM，不参与 guest 枚举）。 */

static void goldfish_pstore_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = goldfish_pstore_realize;
    dc->unrealize = goldfish_pstore_unrealize;
    dc->desc = "goldfish emulated persistent storage ram";
    device_class_set_props(dc, goldfish_pstore_properties);
}

static const TypeInfo goldfish_pstore_info = {
    .name = TYPE_GOLDFISH_PSTORE,
    .parent = TYPE_DEVICE,
    .instance_size = sizeof(goldfish_pstore),

    .class_init = goldfish_pstore_class_init,
};

static void goldfish_pstore_register(void)
{
    type_register_static(&goldfish_pstore_info);
}

type_init(goldfish_pstore_register);





