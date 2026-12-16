/* P0 local: C shim isolating the C++ glue from QEMU's C++-incompatible C headers.
 * Provides the migration I/O declarations (via migration/qemu-file-types.h) and
 * qemu_peek_buffer. Goldfish handle types come from host-common/goldfish_pipe.h. */
#ifndef HW_MISC_GOLDFISH_PIPE_SHIM_H
#define HW_MISC_GOLDFISH_PIPE_SHIM_H

#include <stdint.h>
#include <stddef.h>
#include "qemu/typedefs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Forward-declare the real QEMUFile (defined in migration/migration.h). */
typedef struct QEMUFile QEMUFile;

#ifndef _QEMU_TYPEDEFS_H
typedef uint64_t hwaddr;
#endif

/* coroutine_mixed_fn is normally from qemu/osdep.h; define for standalone. */
#ifndef coroutine_mixed_fn
#define coroutine_mixed_fn
#endif

/* Real migration I/O declarations (C++-compatible header). */
#include "migration/qemu-file-types.h"

size_t qemu_peek_buffer(QEMUFile *f, uint8_t **buf, size_t size, size_t offset);

/* Guest physical memory map/unmap (QEMU 11 removed these; shim in goldfish_pipe.c). */
void *cpu_physical_memory_map(hwaddr addr, hwaddr *plen, bool is_write);
void cpu_physical_memory_unmap(void *ptr, hwaddr len, bool is_write, hwaddr access_len);

/* iothread mutex (qemu/main-loop.h is C++-incompatible; real impl in libqemuutil). */
void qemu_mutex_lock_iothread(void);
void qemu_mutex_unlock_iothread(void);
int qemu_mutex_iothread_locked(void);

#ifdef __cplusplus
}
#endif

#endif /* HW_MISC_GOLDFISH_PIPE_SHIM_H */