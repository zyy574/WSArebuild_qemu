/* P0 P3.4：转发到官方 aemu36 头。
 * 仓库里这份 vm_operations.h 比 aemu36（T3-lite / libandroid-emu-shared 同源）
 * 新，QAndroidVmOperations 的字段顺序不一致（physicalMemoryGetAddr 在本仓是 0xB8，
 * 官方 aemu 库编译期按 0xB0 取用），混用会让 sVmOps->physicalMemoryGetAddr 读成 NULL
 * 并跳到 0 执行（0xC0000005 / ExceptionInformation=[8,0]）。
 * 版本统一：一律用官方这份。改动见交付-P0-阶段3-P3.4。
 */
#include "D:/aemu36/host-common/include/host-common/vm_operations.h"
