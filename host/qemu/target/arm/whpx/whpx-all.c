/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * QEMU Windows Hypervisor Platform accelerator (WHPX)
 *
 * Copyright (c) 2025 Mohamed Mediouni
 *
 */

#include "qemu/osdep.h"
#include "cpu.h"
#include "system/address-spaces.h"
#include "system/ioport.h"
#include "gdbstub/helpers.h"
#include "qemu/accel.h"
#include "accel/accel-ops.h"
#include "system/whpx.h"
#include "system/cpus.h"
#include "system/runstate.h"
#include "qemu/main-loop.h"
#include "hw/core/boards.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/qapi-types-common.h"
#include "qapi/qapi-visit-common.h"
#include "migration/blocker.h"
#include "accel/accel-cpu-target.h"
#include <winerror.h>

#include "syndrome.h"
#include "target/arm/cpregs.h"
#include "internals.h"

#include "system/whpx-internal.h"
#include "system/whpx-accel-ops.h"
#include "system/whpx-all.h"
#include "system/whpx-common.h"
#include "whpx_arm.h"
#include "hw/arm/bsa.h"
#include "arm-powerctl.h"

#include <winhvplatform.h>
#include <winhvplatformdefs.h>
#include <winreg.h>

typedef struct ARMHostCPUFeatures {
    ARMISARegisters isar;
    uint64_t features;
    uint64_t midr;
    uint32_t reset_sctlr;
    const char *dtb_compatible;
} ARMHostCPUFeatures;

static ARMHostCPUFeatures arm_host_cpu_features;

typedef struct WHPXRegMatch {
   WHV_REGISTER_NAME reg;
   uint64_t offset;
} WHPXRegMatch;

static const WHPXRegMatch whpx_reg_match[] = {
    { WHvArm64RegisterX0,   offsetof(CPUARMState, xregs[0]) },
    { WHvArm64RegisterX1,   offsetof(CPUARMState, xregs[1]) },
    { WHvArm64RegisterX2,   offsetof(CPUARMState, xregs[2]) },
    { WHvArm64RegisterX3,   offsetof(CPUARMState, xregs[3]) },
    { WHvArm64RegisterX4,   offsetof(CPUARMState, xregs[4]) },
    { WHvArm64RegisterX5,   offsetof(CPUARMState, xregs[5]) },
    { WHvArm64RegisterX6,   offsetof(CPUARMState, xregs[6]) },
    { WHvArm64RegisterX7,   offsetof(CPUARMState, xregs[7]) },
    { WHvArm64RegisterX8,   offsetof(CPUARMState, xregs[8]) },
    { WHvArm64RegisterX9,   offsetof(CPUARMState, xregs[9]) },
    { WHvArm64RegisterX10,  offsetof(CPUARMState, xregs[10]) },
    { WHvArm64RegisterX11,  offsetof(CPUARMState, xregs[11]) },
    { WHvArm64RegisterX12,  offsetof(CPUARMState, xregs[12]) },
    { WHvArm64RegisterX13,  offsetof(CPUARMState, xregs[13]) },
    { WHvArm64RegisterX14,  offsetof(CPUARMState, xregs[14]) },
    { WHvArm64RegisterX15,  offsetof(CPUARMState, xregs[15]) },
    { WHvArm64RegisterX16,  offsetof(CPUARMState, xregs[16]) },
    { WHvArm64RegisterX17,  offsetof(CPUARMState, xregs[17]) },
    { WHvArm64RegisterX18,  offsetof(CPUARMState, xregs[18]) },
    { WHvArm64RegisterX19,  offsetof(CPUARMState, xregs[19]) },
    { WHvArm64RegisterX20,  offsetof(CPUARMState, xregs[20]) },
    { WHvArm64RegisterX21,  offsetof(CPUARMState, xregs[21]) },
    { WHvArm64RegisterX22,  offsetof(CPUARMState, xregs[22]) },
    { WHvArm64RegisterX23,  offsetof(CPUARMState, xregs[23]) },
    { WHvArm64RegisterX24,  offsetof(CPUARMState, xregs[24]) },
    { WHvArm64RegisterX25,  offsetof(CPUARMState, xregs[25]) },
    { WHvArm64RegisterX26,  offsetof(CPUARMState, xregs[26]) },
    { WHvArm64RegisterX27,  offsetof(CPUARMState, xregs[27]) },
    { WHvArm64RegisterX28,  offsetof(CPUARMState, xregs[28]) },
    { WHvArm64RegisterFp,   offsetof(CPUARMState, xregs[29]) },
    { WHvArm64RegisterLr,   offsetof(CPUARMState, xregs[30]) },
    { WHvArm64RegisterPc,   offsetof(CPUARMState, pc) },
};

static const WHPXRegMatch whpx_fpreg_match[] = {
    { WHvArm64RegisterQ0,  offsetof(CPUARMState, vfp.zregs[0]) },
    { WHvArm64RegisterQ1,  offsetof(CPUARMState, vfp.zregs[1]) },
    { WHvArm64RegisterQ2,  offsetof(CPUARMState, vfp.zregs[2]) },
    { WHvArm64RegisterQ3,  offsetof(CPUARMState, vfp.zregs[3]) },
    { WHvArm64RegisterQ4,  offsetof(CPUARMState, vfp.zregs[4]) },
    { WHvArm64RegisterQ5,  offsetof(CPUARMState, vfp.zregs[5]) },
    { WHvArm64RegisterQ6,  offsetof(CPUARMState, vfp.zregs[6]) },
    { WHvArm64RegisterQ7,  offsetof(CPUARMState, vfp.zregs[7]) },
    { WHvArm64RegisterQ8,  offsetof(CPUARMState, vfp.zregs[8]) },
    { WHvArm64RegisterQ9,  offsetof(CPUARMState, vfp.zregs[9]) },
    { WHvArm64RegisterQ10, offsetof(CPUARMState, vfp.zregs[10]) },
    { WHvArm64RegisterQ11, offsetof(CPUARMState, vfp.zregs[11]) },
    { WHvArm64RegisterQ12, offsetof(CPUARMState, vfp.zregs[12]) },
    { WHvArm64RegisterQ13, offsetof(CPUARMState, vfp.zregs[13]) },
    { WHvArm64RegisterQ14, offsetof(CPUARMState, vfp.zregs[14]) },
    { WHvArm64RegisterQ15, offsetof(CPUARMState, vfp.zregs[15]) },
    { WHvArm64RegisterQ16, offsetof(CPUARMState, vfp.zregs[16]) },
    { WHvArm64RegisterQ17, offsetof(CPUARMState, vfp.zregs[17]) },
    { WHvArm64RegisterQ18, offsetof(CPUARMState, vfp.zregs[18]) },
    { WHvArm64RegisterQ19, offsetof(CPUARMState, vfp.zregs[19]) },
    { WHvArm64RegisterQ20, offsetof(CPUARMState, vfp.zregs[20]) },
    { WHvArm64RegisterQ21, offsetof(CPUARMState, vfp.zregs[21]) },
    { WHvArm64RegisterQ22, offsetof(CPUARMState, vfp.zregs[22]) },
    { WHvArm64RegisterQ23, offsetof(CPUARMState, vfp.zregs[23]) },
    { WHvArm64RegisterQ24, offsetof(CPUARMState, vfp.zregs[24]) },
    { WHvArm64RegisterQ25, offsetof(CPUARMState, vfp.zregs[25]) },
    { WHvArm64RegisterQ26, offsetof(CPUARMState, vfp.zregs[26]) },
    { WHvArm64RegisterQ27, offsetof(CPUARMState, vfp.zregs[27]) },
    { WHvArm64RegisterQ28, offsetof(CPUARMState, vfp.zregs[28]) },
    { WHvArm64RegisterQ29, offsetof(CPUARMState, vfp.zregs[29]) },
    { WHvArm64RegisterQ30, offsetof(CPUARMState, vfp.zregs[30]) },
    { WHvArm64RegisterQ31, offsetof(CPUARMState, vfp.zregs[31]) },
};

struct whpx_sreg_match {
    WHV_REGISTER_NAME reg;
    uint32_t key;
    bool global;
    uint32_t cp_idx;
};

static struct whpx_sreg_match whpx_sreg_match[] = {
    { WHvArm64RegisterDbgbvr0El1, ENCODE_AA64_CP_REG(2, 0, 0, 0, 4) },
    { WHvArm64RegisterDbgbcr0El1, ENCODE_AA64_CP_REG(2, 0, 0, 0, 5) },
    { WHvArm64RegisterDbgwvr0El1, ENCODE_AA64_CP_REG(2, 0, 0, 0, 6) },
    { WHvArm64RegisterDbgwcr0El1, ENCODE_AA64_CP_REG(2, 0, 0, 0, 7) },

    { WHvArm64RegisterDbgbvr1El1, ENCODE_AA64_CP_REG(2, 0, 0, 1, 4) },
    { WHvArm64RegisterDbgbcr1El1, ENCODE_AA64_CP_REG(2, 0, 0, 1, 5) },
    { WHvArm64RegisterDbgwvr1El1, ENCODE_AA64_CP_REG(2, 0, 0, 1, 6) },
    { WHvArm64RegisterDbgwcr1El1, ENCODE_AA64_CP_REG(2, 0, 0, 1, 7) },

    { WHvArm64RegisterDbgbvr2El1, ENCODE_AA64_CP_REG(2, 0, 0, 2, 4) },
    { WHvArm64RegisterDbgbcr2El1, ENCODE_AA64_CP_REG(2, 0, 0, 2, 5) },
    { WHvArm64RegisterDbgwvr2El1, ENCODE_AA64_CP_REG(2, 0, 0, 2, 6) },
    { WHvArm64RegisterDbgwcr2El1, ENCODE_AA64_CP_REG(2, 0, 0, 2, 7) },

    { WHvArm64RegisterDbgbvr3El1, ENCODE_AA64_CP_REG(2, 0, 0, 3, 4) },
    { WHvArm64RegisterDbgbcr3El1, ENCODE_AA64_CP_REG(2, 0, 0, 3, 5) },
    { WHvArm64RegisterDbgwvr3El1, ENCODE_AA64_CP_REG(2, 0, 0, 3, 6) },
    { WHvArm64RegisterDbgwcr3El1, ENCODE_AA64_CP_REG(2, 0, 0, 3, 7) },

    { WHvArm64RegisterDbgbvr4El1, ENCODE_AA64_CP_REG(2, 0, 0, 4, 4) },
    { WHvArm64RegisterDbgbcr4El1, ENCODE_AA64_CP_REG(2, 0, 0, 4, 5) },
    { WHvArm64RegisterDbgwvr4El1, ENCODE_AA64_CP_REG(2, 0, 0, 4, 6) },
    { WHvArm64RegisterDbgwcr4El1, ENCODE_AA64_CP_REG(2, 0, 0, 4, 7) },

    { WHvArm64RegisterDbgbvr5El1, ENCODE_AA64_CP_REG(2, 0, 0, 5, 4) },
    { WHvArm64RegisterDbgbcr5El1, ENCODE_AA64_CP_REG(2, 0, 0, 5, 5) },
    { WHvArm64RegisterDbgwvr5El1, ENCODE_AA64_CP_REG(2, 0, 0, 5, 6) },
    { WHvArm64RegisterDbgwcr5El1, ENCODE_AA64_CP_REG(2, 0, 0, 5, 7) },

    { WHvArm64RegisterDbgbvr6El1, ENCODE_AA64_CP_REG(2, 0, 0, 6, 4) },
    { WHvArm64RegisterDbgbcr6El1, ENCODE_AA64_CP_REG(2, 0, 0, 6, 5) },
    { WHvArm64RegisterDbgwvr6El1, ENCODE_AA64_CP_REG(2, 0, 0, 6, 6) },
    { WHvArm64RegisterDbgwcr6El1, ENCODE_AA64_CP_REG(2, 0, 0, 6, 7) },

    { WHvArm64RegisterDbgbvr7El1, ENCODE_AA64_CP_REG(2, 0, 0, 7, 4) },
    { WHvArm64RegisterDbgbcr7El1, ENCODE_AA64_CP_REG(2, 0, 0, 7, 5) },
    { WHvArm64RegisterDbgwvr7El1, ENCODE_AA64_CP_REG(2, 0, 0, 7, 6) },
    { WHvArm64RegisterDbgwcr7El1, ENCODE_AA64_CP_REG(2, 0, 0, 7, 7) },

    { WHvArm64RegisterDbgbvr8El1, ENCODE_AA64_CP_REG(2, 0, 0, 8, 4) },
    { WHvArm64RegisterDbgbcr8El1, ENCODE_AA64_CP_REG(2, 0, 0, 8, 5) },
    { WHvArm64RegisterDbgwvr8El1, ENCODE_AA64_CP_REG(2, 0, 0, 8, 6) },
    { WHvArm64RegisterDbgwcr8El1, ENCODE_AA64_CP_REG(2, 0, 0, 8, 7) },

    { WHvArm64RegisterDbgbvr9El1, ENCODE_AA64_CP_REG(2, 0, 0, 9, 4) },
    { WHvArm64RegisterDbgbcr9El1, ENCODE_AA64_CP_REG(2, 0, 0, 9, 5) },
    { WHvArm64RegisterDbgwvr9El1, ENCODE_AA64_CP_REG(2, 0, 0, 9, 6) },
    { WHvArm64RegisterDbgwcr9El1, ENCODE_AA64_CP_REG(2, 0, 0, 9, 7) },

    { WHvArm64RegisterDbgbvr10El1, ENCODE_AA64_CP_REG(2, 0, 0, 10, 4) },
    { WHvArm64RegisterDbgbcr10El1, ENCODE_AA64_CP_REG(2, 0, 0, 10, 5) },
    { WHvArm64RegisterDbgwvr10El1, ENCODE_AA64_CP_REG(2, 0, 0, 10, 6) },
    { WHvArm64RegisterDbgwcr10El1, ENCODE_AA64_CP_REG(2, 0, 0, 10, 7) },

    { WHvArm64RegisterDbgbvr11El1, ENCODE_AA64_CP_REG(2, 0, 0, 11, 4) },
    { WHvArm64RegisterDbgbcr11El1, ENCODE_AA64_CP_REG(2, 0, 0, 11, 5) },
    { WHvArm64RegisterDbgwvr11El1, ENCODE_AA64_CP_REG(2, 0, 0, 11, 6) },
    { WHvArm64RegisterDbgwcr11El1, ENCODE_AA64_CP_REG(2, 0, 0, 11, 7) },

    { WHvArm64RegisterDbgbvr12El1, ENCODE_AA64_CP_REG(2, 0, 0, 12, 4) },
    { WHvArm64RegisterDbgbcr12El1, ENCODE_AA64_CP_REG(2, 0, 0, 12, 5) },
    { WHvArm64RegisterDbgwvr12El1, ENCODE_AA64_CP_REG(2, 0, 0, 12, 6) },
    { WHvArm64RegisterDbgwcr12El1, ENCODE_AA64_CP_REG(2, 0, 0, 12, 7) },

    { WHvArm64RegisterDbgbvr13El1, ENCODE_AA64_CP_REG(2, 0, 0, 13, 4) },
    { WHvArm64RegisterDbgbcr13El1, ENCODE_AA64_CP_REG(2, 0, 0, 13, 5) },
    { WHvArm64RegisterDbgwvr13El1, ENCODE_AA64_CP_REG(2, 0, 0, 13, 6) },
    { WHvArm64RegisterDbgwcr13El1, ENCODE_AA64_CP_REG(2, 0, 0, 13, 7) },

    { WHvArm64RegisterDbgbvr14El1, ENCODE_AA64_CP_REG(2, 0, 0, 14, 4) },
    { WHvArm64RegisterDbgbcr14El1, ENCODE_AA64_CP_REG(2, 0, 0, 14, 5) },
    { WHvArm64RegisterDbgwvr14El1, ENCODE_AA64_CP_REG(2, 0, 0, 14, 6) },
    { WHvArm64RegisterDbgwcr14El1, ENCODE_AA64_CP_REG(2, 0, 0, 14, 7) },

    { WHvArm64RegisterDbgbvr15El1, ENCODE_AA64_CP_REG(2, 0, 0, 15, 4) },
    { WHvArm64RegisterDbgbcr15El1, ENCODE_AA64_CP_REG(2, 0, 0, 15, 5) },
    { WHvArm64RegisterDbgwvr15El1, ENCODE_AA64_CP_REG(2, 0, 0, 15, 6) },
    { WHvArm64RegisterDbgwcr15El1, ENCODE_AA64_CP_REG(2, 0, 0, 15, 7) },
#ifdef SYNC_NO_RAW_REGS
    /*
     * The registers below are manually synced on init because they are
     * marked as NO_RAW. We still list them to make number space sync easier.
     */
    { WHvArm64RegisterMidrEl1, ENCODE_AA64_CP_REG(3, 0, 0, 0, 0) },
    { WHvArm64RegisterMpidrEl1, ENCODE_AA64_CP_REG(3, 0, 0, 0, 5) },
    { WHvArm64RegisterIdAa64Pfr0El1, ENCODE_AA64_CP_REG(3, 0, 0, 4, 0) },
#endif
#ifdef SYNC_CONST_ID_REGS
    /* ID registers are ARM_CP_CONST (writes ignored).  */
    { WHvArm64RegisterIdAa64Pfr1El1, ENCODE_AA64_CP_REG(3, 0, 0, 4, 1), true },
    { WHvArm64RegisterIdAa64Dfr0El1, ENCODE_AA64_CP_REG(3, 0, 0, 5, 0), true },
    { WHvArm64RegisterIdAa64Dfr1El1, ENCODE_AA64_CP_REG(3, 0, 0, 5, 1), true },
    { WHvArm64RegisterIdAa64Isar0El1, ENCODE_AA64_CP_REG(3, 0, 0, 6, 0), true },
    { WHvArm64RegisterIdAa64Isar1El1, ENCODE_AA64_CP_REG(3, 0, 0, 6, 1), true },
#ifdef SYNC_NO_MMFR0
    /* We keep the hardware MMFR0 around. HW limits are there anyway */
    { WHvArm64RegisterIdAa64Mmfr0El1, ENCODE_AA64_CP_REG(3, 0, 0, 7, 0) },
#endif
    { WHvArm64RegisterIdAa64Mmfr1El1, ENCODE_AA64_CP_REG(3, 0, 0, 7, 1), true },
    { WHvArm64RegisterIdAa64Mmfr2El1, ENCODE_AA64_CP_REG(3, 0, 0, 7, 2), true },
    { WHvArm64RegisterIdAa64Mmfr3El1, ENCODE_AA64_CP_REG(3, 0, 0, 7, 3), true },
#endif

    { WHvArm64RegisterMdscrEl1, ENCODE_AA64_CP_REG(2, 0, 0, 2, 2) },
    { WHvArm64RegisterSctlrEl1, ENCODE_AA64_CP_REG(3, 0, 1, 0, 0) },
    { WHvArm64RegisterCpacrEl1, ENCODE_AA64_CP_REG(3, 0, 1, 0, 2) },
    { WHvArm64RegisterTtbr0El1, ENCODE_AA64_CP_REG(3, 0, 2, 0, 0) },
    { WHvArm64RegisterTtbr1El1, ENCODE_AA64_CP_REG(3, 0, 2, 0, 1) },
    { WHvArm64RegisterTcrEl1, ENCODE_AA64_CP_REG(3, 0, 2, 0, 2) },

    { WHvArm64RegisterApiAKeyLoEl1, ENCODE_AA64_CP_REG(3, 0, 2, 1, 0) },
    { WHvArm64RegisterApiAKeyHiEl1, ENCODE_AA64_CP_REG(3, 0, 2, 1, 1) },
    { WHvArm64RegisterApiBKeyLoEl1, ENCODE_AA64_CP_REG(3, 0, 2, 1, 2) },
    { WHvArm64RegisterApiBKeyHiEl1, ENCODE_AA64_CP_REG(3, 0, 2, 1, 3) },
    { WHvArm64RegisterApdAKeyLoEl1, ENCODE_AA64_CP_REG(3, 0, 2, 2, 0) },
    { WHvArm64RegisterApdAKeyHiEl1, ENCODE_AA64_CP_REG(3, 0, 2, 2, 1) },
    { WHvArm64RegisterApdBKeyLoEl1, ENCODE_AA64_CP_REG(3, 0, 2, 2, 2) },
    { WHvArm64RegisterApdBKeyHiEl1, ENCODE_AA64_CP_REG(3, 0, 2, 2, 3) },
    { WHvArm64RegisterApgAKeyLoEl1, ENCODE_AA64_CP_REG(3, 0, 2, 3, 0) },
    { WHvArm64RegisterApgAKeyHiEl1, ENCODE_AA64_CP_REG(3, 0, 2, 3, 1) },

    { WHvArm64RegisterSpsrEl1, ENCODE_AA64_CP_REG(3, 0, 4, 0, 0) },
    { WHvArm64RegisterElrEl1, ENCODE_AA64_CP_REG(3, 0, 4, 0, 1) },
    { WHvArm64RegisterSpEl0, ENCODE_AA64_CP_REG(3, 0, 4, 1, 0) },
    { WHvArm64RegisterEsrEl1, ENCODE_AA64_CP_REG(3, 0, 5, 2, 0) },
    { WHvArm64RegisterFarEl1, ENCODE_AA64_CP_REG(3, 0, 6, 0, 0) },
    { WHvArm64RegisterParEl1, ENCODE_AA64_CP_REG(3, 0, 7, 4, 0) },
    { WHvArm64RegisterMairEl1, ENCODE_AA64_CP_REG(3, 0, 10, 2, 0) },
    { WHvArm64RegisterVbarEl1, ENCODE_AA64_CP_REG(3, 0, 12, 0, 0) },
    { WHvArm64RegisterContextidrEl1, ENCODE_AA64_CP_REG(3, 0, 13, 0, 1) },
    { WHvArm64RegisterTpidrEl1, ENCODE_AA64_CP_REG(3, 0, 13, 0, 4) },
    { WHvArm64RegisterCntkctlEl1, ENCODE_AA64_CP_REG(3, 0, 14, 1, 0) },
    { WHvArm64RegisterCsselrEl1, ENCODE_AA64_CP_REG(3, 2, 0, 0, 0) },
    { WHvArm64RegisterTpidrEl0, ENCODE_AA64_CP_REG(3, 3, 13, 0, 2) },
    { WHvArm64RegisterTpidrroEl0, ENCODE_AA64_CP_REG(3, 3, 13, 0, 3) },
    { WHvArm64RegisterCntvCtlEl0, ENCODE_AA64_CP_REG(3, 3, 14, 3, 1) },
    { WHvArm64RegisterCntvCvalEl0, ENCODE_AA64_CP_REG(3, 3, 14, 3, 2) },
    { WHvArm64RegisterSpEl1, ENCODE_AA64_CP_REG(3, 4, 4, 1, 0) },
};

HRESULT whpx_set_exception_exit_bitmap(UINT64 exceptions)
{
    if (exceptions != 0) {
        return E_NOTIMPL;
    }
    return ERROR_SUCCESS;
}
void whpx_apply_breakpoints(
    struct whpx_breakpoint_collection *breakpoints,
    CPUState *cpu,
    bool resuming)
{
    /* Breakpoints aren’t supported on this platform */
}
void whpx_translate_cpu_breakpoints(
    struct whpx_breakpoints *breakpoints,
    CPUState *cpu,
    int cpu_breakpoint_count)
{
    /* Breakpoints aren’t supported on this platform */
}

void whpx_arch_destroy_vcpu(CPUState *cpu)
{
    /* currently empty on Arm */
}

static void whpx_get_global_reg(WHV_REGISTER_NAME reg, WHV_REGISTER_VALUE *val)
{
    struct whpx_state *whpx = &whpx_global;
    HRESULT hr;

    hr = whp_dispatch.WHvGetVirtualProcessorRegisters(whpx->partition, WHV_ANY_VP,
         &reg, 1, val);

    if (FAILED(hr)) {
        error_report("WHPX: Failed to get register %08x, hr=%08lx", reg, hr);
    }
}

static void whpx_set_global_reg(WHV_REGISTER_NAME reg, WHV_REGISTER_VALUE val)
{
    struct whpx_state *whpx = &whpx_global;
    HRESULT hr;
    hr = whp_dispatch.WHvSetVirtualProcessorRegisters(whpx->partition, WHV_ANY_VP,
         &reg, 1, &val);

    if (FAILED(hr)) {
        error_report("WHPX: Failed to set register %08x, hr=%08lx", reg, hr);
    }
}

static uint64_t whpx_get_gp_reg(CPUState *cpu, int rt)
{
    assert(rt <= 31);
    if (rt == 31) {
        return 0;
    }
    WHV_REGISTER_NAME reg = WHvArm64RegisterX0 + rt;
    WHV_REGISTER_VALUE val;
    whpx_get_reg(cpu, reg, &val);

    return val.Reg64;
}

static void whpx_set_gp_reg(CPUState *cpu, int rt, uint64_t val)
{
    assert(rt < 31);
    WHV_REGISTER_NAME reg = WHvArm64RegisterX0 + rt;
    WHV_REGISTER_VALUE reg_val = {.Reg64 = val};

    whpx_set_reg(cpu, reg, reg_val);
}

static int whpx_handle_mmio(CPUState *cpu, WHV_MEMORY_ACCESS_CONTEXT *ctx)
{
    uint64_t syndrome = ctx->Syndrome;

    bool isv = FIELD_EX32(syndrome, DABORT_ISS, ISV);
    bool iswrite = FIELD_EX32(syndrome, DABORT_ISS, WNR);
    bool sse = FIELD_EX32(syndrome, DABORT_ISS, SSE);
    uint32_t sas = FIELD_EX32(syndrome, DABORT_ISS, SAS);
    uint32_t len = 1 << sas;
    uint32_t srt = FIELD_EX32(syndrome, DABORT_ISS, SRT);
    uint32_t cm = FIELD_EX32(syndrome, DABORT_ISS, CM);
    uint64_t val = 0;

    assert(syn_get_ec(syndrome) == EC_DATAABORT);
    assert(!cm);
    assert(isv);

    if (iswrite) {
        val = whpx_get_gp_reg(cpu, srt);
        address_space_write(&address_space_memory,
                            ctx->Gpa,
                            MEMTXATTRS_UNSPECIFIED, &val, len);
    } else {
        address_space_read(&address_space_memory,
                           ctx->Gpa,
                           MEMTXATTRS_UNSPECIFIED, &val, len);
        if (sse) {
            val = sextract64(val, 0, len * 8);
        }
        whpx_set_gp_reg(cpu, srt, val);
    }

    return 0;
}

static void whpx_psci_cpu_off(ARMCPU *arm_cpu)
{
    int32_t ret = arm_set_cpu_off(arm_cpu_mp_affinity(arm_cpu));
    assert(ret == QEMU_ARM_POWERCTL_RET_SUCCESS);
}

#ifdef _WIN32
/* P0 (T05 V1): soft-bind this vCPU thread to the highest-EfficiencyClass
 * CPU cluster. Default mode is only a scheduler HINT:
 * SetThreadIdealProcessorEx names a big-core logical processor, but the
 * thread's allowed CPU set stays the whole system (no affinitized subset),
 * so Windows core parking keeps accounting for it as normal movable work
 * and cannot get stuck parking the subset the vCPU is restricted to
 * (MS Learn: core parking is not always optimal when threads are
 * affinitized to a non-trivial subset of CPUs). The old CPU-set binding
 * (which left the big cluster parked at its min P-state under load) is
 * kept for A/B via env value "cpuset".
 * Env-gated: P0_VCPU_BIGBIND=1 (or "ideal") -> ideal-processor hint;
 *            P0_VCPU_BIGBIND=cpuset          -> SetThreadSelectedCpuSets.
 * SMT is not enabled yet: ideal targets are chosen per physical core
 * (RelationProcessorCore), never per logical SMT sibling.
 * One log line per vCPU. */
typedef BOOL (WINAPI *P0PFN_GetSystemCpuSetInformation)(
    SYSTEM_CPU_SET_INFORMATION *, ULONG, PULONG, HANDLE, ULONG);
typedef BOOL (WINAPI *P0PFN_SetThreadSelectedCpuSets)(
    HANDLE, const ULONG *, ULONG);
typedef BOOL (WINAPI *P0PFN_SetThreadIdealProcessorEx)(
    HANDLE, PPROCESSOR_NUMBER, PPROCESSOR_NUMBER);

/* P0 (ARM64 EcoQoS): mark this QEMU process as performance-sensitive by
 * clearing ExecutionSpeed throttling on the process itself. This is a
 * process attribute (SetProcessInformation/ProcessPowerThrottling), not a
 * system power-plan/registry change, and is inherited by threads/vCPUs.
 * Done once before the first vCPU runs. */
typedef struct {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
} P0_POWER_THROTTLING_STATE;
typedef BOOL (WINAPI *P0PFN_SetProcessInformation)(
    HANDLE, int, LPVOID, DWORD);
typedef BOOL (WINAPI *P0PFN_GetProcessInformation)(
    HANDLE, int, LPVOID, DWORD);

static void p0_whpx_disable_ecoqos(void)
{
    static bool s_done;
    P0_POWER_THROTTLING_STATE st;
    P0_POWER_THROTTLING_STATE got;
    P0PFN_SetProcessInformation pSet;
    P0PFN_GetProcessInformation pGet;
    HMODULE k32;
    BOOL ok = FALSE;
    BOOL qok = FALSE;

    if (s_done) {
        return;
    }
    s_done = true;
    /* ProcessPowerThrottling == 4; struct version 1; EXECUTION_SPEED bit 0.
     * StateMask=0 with ControlMask=1 opts out of EcoQoS throttling. */
    st.Version = 1;
    st.ControlMask = 1;
    st.StateMask = 0;
    got.Version = 0;
    got.ControlMask = 0;
    got.StateMask = 0;
    k32 = GetModuleHandleW(L"kernel32.dll");
    pSet = (P0PFN_SetProcessInformation)
        (k32 ? (void *)GetProcAddress(k32, "SetProcessInformation") : NULL);
    pGet = (P0PFN_GetProcessInformation)
        (k32 ? (void *)GetProcAddress(k32, "GetProcessInformation") : NULL);
    if (pSet) {
        ok = pSet(GetCurrentProcess(), 4, &st, sizeof(st));
    }
    if (pGet) {
        qok = pGet(GetCurrentProcess(), 4, &got, sizeof(got));
    }
    fprintf(stderr, "[p0-vcpu-ecoqos] opt_out ok=%d verify=%d control=0x%lx state=0x%lx\n",
            (int)ok, (int)qok, (unsigned long)got.ControlMask,
            (unsigned long)got.StateMask);
    fflush(stderr);
}

static void p0_sort_cpu_list(USHORT *grp, BYTE *num, ULONG n)
{
    ULONG k;

    /* Order by (Group, LogicalProcessorIndex) so vCPU -> host core mapping is
     * deterministic. */
    for (k = 1; k < n; k++) {
        USHORT g = grp[k];
        BYTE c = num[k];
        ULONG j = k;

        while (j > 0 && (grp[j - 1] > g ||
                         (grp[j - 1] == g && num[j - 1] > c))) {
            grp[j] = grp[j - 1];
            num[j] = num[j - 1];
            j--;
        }
        grp[j] = g;
        num[j] = c;
    }
}

typedef struct {
    USHORT grp;
    BYTE num;
    BYTE eff;
    unsigned threads;
} P0PhysCore;

/* Collect one representative logical processor per physical core.  Windows
 * exposes SMT siblings as separate logical CPUs with the same EfficiencyClass;
 * mapping guest vCPUs by logical-processor index would therefore place two
 * vCPUs on two threads of the same physical core.  SMT is intentionally not
 * exposed to the guest for now: choose the lowest logical index in each core
 * as the deterministic ideal target and leave its siblings to the host
 * scheduler. */
static ULONG p0_collect_phys_cores(const SYSTEM_CPU_SET_INFORMATION *info,
                                   ULONG info_len, P0PhysCore **out,
                                   ULONG *smt_ignored)
{
    typedef BOOL (WINAPI *P0PFN_GetLogicalProcessorInformationEx)(
        LOGICAL_PROCESSOR_RELATIONSHIP,
        PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, PDWORD);
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    P0PFN_GetLogicalProcessorInformationEx pGet;
    DWORD len = 0, off;
    BYTE *buf;
    P0PhysCore *cores;
    ULONG cap, n = 0, smt = 0, i;

    *out = NULL;
    if (smt_ignored) {
        *smt_ignored = 0;
    }
    pGet = (P0PFN_GetLogicalProcessorInformationEx)
        (k32 ? (void *)GetProcAddress(k32,
                                      "GetLogicalProcessorInformationEx")
             : NULL);
    if (!pGet) {
        return 0;
    }
    pGet(RelationProcessorCore, NULL, &len);
    if (!len) {
        return 0;
    }
    buf = g_malloc0(len);
    if (!pGet(RelationProcessorCore,
              (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &len)) {
        g_free(buf);
        return 0;
    }
    cap = len / 8 + 1;
    cores = g_malloc0(sizeof(*cores) * cap);
    for (off = 0; off + sizeof(DWORD) * 2 <= len;) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)(buf + off);

        if (e->Size < sizeof(DWORD) * 2 || off + e->Size > len) {
            break;
        }
        if (e->Relationship == RelationProcessorCore) {
            USHORT best_g = 0xffff;
            BYTE best_n = 0;
            unsigned threads = 0, bit;
            WORD gi;

            for (gi = 0; gi < e->Processor.GroupCount; gi++) {
                USHORT g = e->Processor.GroupMask[gi].Group;
                KAFFINITY mask = e->Processor.GroupMask[gi].Mask;

                for (bit = 0; bit < sizeof(KAFFINITY) * 8; bit++) {
                    if (mask & ((KAFFINITY)1 << bit)) {
                        threads++;
                        if (g < best_g || (g == best_g && bit < best_n)) {
                            best_g = g;
                            best_n = (BYTE)bit;
                        }
                    }
                }
            }
            if (threads && n < cap) {
                BYTE eff = e->Processor.EfficiencyClass;
                bool found = false;

                for (i = 0; i < info_len / sizeof(*info); i++) {
                    if (info[i].Type == CpuSetInformation &&
                        info[i].CpuSet.Group == best_g &&
                        info[i].CpuSet.LogicalProcessorIndex == best_n) {
                        eff = info[i].CpuSet.EfficiencyClass;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    eff = e->Processor.EfficiencyClass;
                }
                cores[n].grp = best_g;
                cores[n].num = best_n;
                cores[n].eff = eff;
                cores[n].threads = threads;
                n++;
                if (threads > 1) {
                    smt += threads - 1;
                }
            }
        }
        off += e->Size;
    }
    g_free(buf);
    if (!n) {
        g_free(cores);
        return 0;
    }
    for (i = 1; i < n; i++) {
        P0PhysCore c = cores[i];
        ULONG j = i;

        while (j > 0 && (cores[j - 1].grp > c.grp ||
                         (cores[j - 1].grp == c.grp &&
                          cores[j - 1].num > c.num))) {
            cores[j] = cores[j - 1];
            j--;
        }
        cores[j] = c;
    }
    *out = cores;
    if (smt_ignored) {
        *smt_ignored = smt;
    }
    return n;
}

static void p0_whpx_soft_bind_big(unsigned cpu_index)
{
    static bool s_bound[128];
    ULONG len = 0, i, n_big = 0, n_little = 0;
    SYSTEM_CPU_SET_INFORMATION *info;
    BYTE max_eff = 0, min_eff = 0;
    const char *env;
    HMODULE k32;
    P0PFN_GetSystemCpuSetInformation pGetInfo;

    if (cpu_index >= 128 || s_bound[cpu_index]) {
        return;
    }
    s_bound[cpu_index] = true;
    env = getenv("P0_VCPU_BIGBIND");
    if (!env || !env[0]) {
        return;
    }
    /* Resolve dynamically: QEMU's _WIN32_WINNT gating hides these
     * declarations even though the struct types are visible. */
    k32 = GetModuleHandleW(L"kernel32.dll");
    pGetInfo = (P0PFN_GetSystemCpuSetInformation)
        (k32 ? (void *)GetProcAddress(k32, "GetSystemCpuSetInformation")
             : NULL);
    if (!pGetInfo) {
        fprintf(stderr, "[p0-vcpu-bind] cpu=%u unresolved\n", cpu_index);
        fflush(stderr);
        return;
    }
    pGetInfo(NULL, 0, &len, GetCurrentProcess(), 0);
    if (!len) {
        return;
    }
    info = g_malloc0(len);
    if (!pGetInfo(info, len, &len, GetCurrentProcess(), 0)) {
        g_free(info);
        return;
    }
    min_eff = 0xff;
    for (i = 0; i < len / sizeof(*info); i++) {
        if (info[i].Type == CpuSetInformation) {
            BYTE eff = info[i].CpuSet.EfficiencyClass;

            if (eff > max_eff) {
                max_eff = eff;
            }
            if (eff < min_eff) {
                min_eff = eff;
            }
        }
    }
    for (i = 0; i < len / sizeof(*info); i++) {
        if (info[i].Type == CpuSetInformation) {
            BYTE eff = info[i].CpuSet.EfficiencyClass;

            if (eff == max_eff) {
                n_big++;
            } else if (eff == min_eff) {
                n_little++;
            }
        }
    }

    if (strcmp(env, "cpuset") == 0) {
        P0PFN_SetThreadSelectedCpuSets pSetSets;
        ULONG *ids;
        BOOL ok;

        pSetSets = (P0PFN_SetThreadSelectedCpuSets)
            (k32 ? (void *)GetProcAddress(k32, "SetThreadSelectedCpuSets")
                 : NULL);
        if (!pSetSets) {
            fprintf(stderr, "[p0-vcpu-bind] cpu=%u mode=cpuset unresolved\n",
                    cpu_index);
            fflush(stderr);
            g_free(info);
            return;
        }
        ids = g_malloc0(sizeof(ULONG) * (n_big + 1));
        n_big = 0;
        for (i = 0; i < len / sizeof(*info); i++) {
            if (info[i].Type == CpuSetInformation &&
                info[i].CpuSet.EfficiencyClass == max_eff) {
                ids[n_big++] = info[i].CpuSet.Id;
            }
        }
        ok = n_big ? pSetSets(GetCurrentThread(), ids, n_big) : FALSE;
        fprintf(stderr, "[p0-vcpu-bind] cpu=%u mode=cpuset eff_max=%u "
                "sets=%u ok=%d\n", cpu_index, (unsigned)max_eff, n_big,
                (int)ok);
        fflush(stderr);
        g_free(ids);
    } else {
        P0PFN_SetThreadIdealProcessorEx pSetIdeal;
        PROCESSOR_NUMBER tgt, prev;
        ULONG cap = len / sizeof(*info) + 1;
        USHORT *grp_big = g_malloc0(sizeof(USHORT) * cap);
        BYTE *num_big = g_malloc0(sizeof(BYTE) * cap);
        USHORT *grp_lit = g_malloc0(sizeof(USHORT) * cap);
        BYTE *num_lit = g_malloc0(sizeof(BYTE) * cap);
        unsigned want_big = 0, want_little = 0;
        const char *split = getenv("P0_VCPU_CLUSTER_SPLIT");
        bool use_split = false;
        P0PhysCore *phys_cores = NULL;
        ULONG n_phys = 0, smt_ignored = 0;
        ULONG idx, k;
        BOOL ok = FALSE;

        if (split && split[0]) {
            unsigned b = 0, l = 0;
            char tail = 0;

            if (sscanf(split, "%u:%u%c", &b, &l, &tail) == 2 &&
                b > 0 && l > 0) {
                want_big = b;
                want_little = l;
            } else {
                fprintf(stderr, "[p0-vcpu-bind] cpu=%u bad_split=%s\n",
                        cpu_index, split);
                fflush(stderr);
            }
        }
        pSetIdeal = (P0PFN_SetThreadIdealProcessorEx)
            (k32 ? (void *)GetProcAddress(k32, "SetThreadIdealProcessorEx")
                 : NULL);
        if (pSetIdeal && n_big) {
            ULONG kb = 0, kl = 0;

            n_phys = p0_collect_phys_cores(info, len, &phys_cores,
                                           &smt_ignored);
            if (n_phys && phys_cores) {
                for (k = 0; k < n_phys; k++) {
                    BYTE eff = phys_cores[k].eff;

                    if (eff == max_eff && kb < cap) {
                        grp_big[kb] = phys_cores[k].grp;
                        num_big[kb] = phys_cores[k].num;
                        kb++;
                    } else if (eff == min_eff && eff != max_eff &&
                               kl < cap) {
                        grp_lit[kl] = phys_cores[k].grp;
                        num_lit[kl] = phys_cores[k].num;
                        kl++;
                    }
                }
                g_free(phys_cores);
                phys_cores = NULL;
            } else {
                /* Fallback when core topology is unavailable: legacy logical
                 * processor list. */
                for (i = 0; i < len / sizeof(*info); i++) {
                    if (info[i].Type == CpuSetInformation) {
                        BYTE eff = info[i].CpuSet.EfficiencyClass;

                        if (eff == max_eff && kb < cap) {
                            grp_big[kb] = info[i].CpuSet.Group;
                            num_big[kb] = info[i].CpuSet.LogicalProcessorIndex;
                            kb++;
                        } else if (eff == min_eff && eff != max_eff &&
                                   kl < cap) {
                            grp_lit[kl] = info[i].CpuSet.Group;
                            num_lit[kl] = info[i].CpuSet.LogicalProcessorIndex;
                            kl++;
                        }
                    }
                }
            }
            n_big = kb;
            n_little = kl;
            p0_sort_cpu_list(grp_big, num_big, n_big);
            p0_sort_cpu_list(grp_lit, num_lit, n_little);

            /* Dual-cluster mode: vCPU [0, want_big) targets host big cores and
             * vCPU [want_big, want_big + want_little) targets host little
             * cores, one vCPU per physical core via ideal hints.  If the host
             * exposes no distinct little class, fall back to the legacy
             * all-big mapping. */
            use_split = (want_big && want_little && n_little);
            if (want_big && want_little && !n_little) {
                fprintf(stderr, "[p0-vcpu-bind] cpu=%u split=%u:%u "
                        "fallback=no_little eff_max=%u eff_min=%u\n",
                        cpu_index, want_big, want_little,
                        (unsigned)max_eff, (unsigned)min_eff);
            }
            memset(&tgt, 0, sizeof(tgt));
            memset(&prev, 0, sizeof(prev));
            if (use_split) {
                bool is_big = cpu_index < want_big;

                if (is_big) {
                    idx = cpu_index % n_big;
                    tgt.Group = grp_big[idx];
                    tgt.Number = num_big[idx];
                } else {
                    idx = (cpu_index - want_big) % n_little;
                    tgt.Group = grp_lit[idx];
                    tgt.Number = num_lit[idx];
                }
            } else {
                idx = cpu_index % n_big;
                tgt.Group = grp_big[idx];
                tgt.Number = num_big[idx];
            }
            ok = pSetIdeal(GetCurrentThread(), &tgt, &prev);
            fprintf(stderr, "[p0-vcpu-bind] cpu=%u mode=ideal eff_max=%u "
                    "eff_min=%u big=%u little=%u phys=%lu smt_ignored=%lu "
                    "phys_fallback=%d split=%u:%u cl=%s "
                    "target=%u:%u prev=%u:%u ok=%d\n",
                    cpu_index, (unsigned)max_eff, (unsigned)min_eff,
                    n_big, n_little, (unsigned long)n_phys,
                    (unsigned long)smt_ignored, n_phys ? 0 : 1,
                    want_big, want_little,
                    use_split ? ((cpu_index < want_big) ? "big" : "little")
                              : "big-fallback",
                    (unsigned)tgt.Group, (unsigned)tgt.Number,
                    (unsigned)prev.Group, (unsigned)prev.Number, (int)ok);
        } else {
            fprintf(stderr, "[p0-vcpu-bind] cpu=%u mode=ideal "
                    "unresolved big=%u\n", cpu_index, n_big);
        }
        fflush(stderr);
        g_free(grp_big);
        g_free(num_big);
        g_free(grp_lit);
        g_free(num_lit);
    }
    g_free(info);
}
#endif

#ifdef _WIN32
/* P0 (v0.5 BUG-03, ARM64): On WoA WHPX, when the guest touches a GPA whose
 * host page was decommitted by ram_block_discard_range() (free-page-reporting
 * / balloon inflate), the exit is WHvRunVpExitReasonGpaIntercept with a zero
 * Syndrome instead of a host access violation caught by the x64 VEH in
 * physmem.c.  Recommit the backing page (256 KiB chunk, same policy as the
 * VEH) and retry the instruction without advancing the PC. */
static volatile LONG64 whpx_p0_recommit_calls;
static volatile LONG64 whpx_p0_recommit_bytes;
static volatile LONG64 whpx_p0_recommit_logs;

static int p0_whpx_recommit_gpa(uint64_t gpa, size_t *len_out)
{
    const size_t hpage = qemu_real_host_page_size();
    const size_t chunk = 256 * 1024;
    hwaddr xlat = 0, plen = 0;
    MemTxAttrs attrs = {};
    MemoryRegion *mr;
    uint8_t *ram;
    uintptr_t lo, hi, host, base;
    uint64_t mrsize;
    SIZE_T len;
    int ok = 0;

    rcu_read_lock();
    mr = address_space_translate(&address_space_memory, gpa, &xlat, &plen,
                                 false, attrs);
    if (!mr || !memory_region_is_ram(mr) || memory_region_is_ram_device(mr)) {
        rcu_read_unlock();
        return 0;
    }
    ram = memory_region_get_ram_ptr(mr);
    mrsize = memory_region_size(mr);
    lo = (uintptr_t)ram;
    hi = lo + mrsize;
    host = (uintptr_t)(ram + xlat);
    if (xlat < mrsize && host >= lo && host < hi) {
        base = host & ~(uintptr_t)(chunk - 1);
        if (base < lo) {
            base = lo & ~(uintptr_t)(hpage - 1);
        }
        len = chunk;
        if (base + len > hi) {
            len = hi - base;
        }
        if (len < hpage) {
            base = host & ~(uintptr_t)(hpage - 1);
            len = hpage;
            if (base + len > hi) {
                len = hi - base;
            }
        }
        if (VirtualAlloc((void *)base, len, MEM_COMMIT, PAGE_READWRITE) == NULL) {
            base = host & ~(uintptr_t)(hpage - 1);
            len = hpage;
            if (VirtualAlloc((void *)base, len, MEM_COMMIT, PAGE_READWRITE) != NULL) {
                ok = 1;
            }
        } else {
            ok = 1;
        }
    }
    rcu_read_unlock();
    if (ok) {
        InterlockedIncrement64(&whpx_p0_recommit_calls);
        InterlockedExchangeAdd64(&whpx_p0_recommit_bytes, (LONG64)len);
        if (len_out) {
            *len_out = (size_t)len;
        }
    }
    return ok;
}
#endif

int whpx_vcpu_run(CPUState *cpu)
{
    HRESULT hr;
    struct whpx_state *whpx = &whpx_global;
    ARMCPU *arm_cpu = ARM_CPU(cpu);
    AccelCPUState *vcpu = cpu->accel;
    int ret;

#ifdef _WIN32
    p0_whpx_disable_ecoqos();
    p0_whpx_soft_bind_big(cpu->cpu_index);
#endif


    g_assert(bql_locked());

    if (whpx->running_cpus++ == 0) {
        ret = whpx_first_vcpu_starting(cpu);
        if (ret != 0) {
            return ret;
        }
    }

    bql_unlock();


    cpu_exec_start(cpu);
    do {
        bool advance_pc = false;
        if (cpu->vcpu_dirty) {
            whpx_set_registers(cpu, WHPX_LEVEL_RUNTIME_STATE);
            cpu->vcpu_dirty = false;
        }

        if (qatomic_read(&cpu->exit_request)) {
            whpx_vcpu_kick(cpu);
        }

        hr = whp_dispatch.WHvRunVirtualProcessor(
            whpx->partition, cpu->cpu_index,
            &vcpu->exit_ctx, sizeof(vcpu->exit_ctx));

        if (FAILED(hr)) {
            error_report("WHPX: Failed to exec a virtual processor,"
                         " hr=%08lx", hr);
            ret = -1;
            break;
        }

        switch (vcpu->exit_ctx.ExitReason) {
        case WHvRunVpExitReasonGpaIntercept:
        case WHvRunVpExitReasonUnmappedGpa:
            if (syn_get_ec(vcpu->exit_ctx.MemoryAccess.Syndrome) != EC_DATAABORT) {
                uint32_t p0syn = vcpu->exit_ctx.MemoryAccess.Syndrome;
#ifdef _WIN32
                if (p0syn == 0) {
                    size_t p0len = 0;
                    if (p0_whpx_recommit_gpa(vcpu->exit_ctx.MemoryAccess.Gpa, &p0len)) {
                        LONG64 n = InterlockedIncrement64(&whpx_p0_recommit_logs);
                        if (n <= 8 || (n & 1023) == 0) {
                            fprintf(stderr, "WHPX-P0: gpa-intercept syn=0 gpa=0x%llx gva=0x%llx pc=0x%llx len=0x%zx -> recommitted (n=%lld)\n",
                                    (unsigned long long)vcpu->exit_ctx.MemoryAccess.Gpa,
                                    (unsigned long long)vcpu->exit_ctx.MemoryAccess.Gva,
                                    (unsigned long long)vcpu->exit_ctx.MemoryAccess.Header.Pc,
                                    p0len, (long long)n);
                            fflush(stderr);
                        }
                        ret = 0;  /* retry the faulting instruction, PC unchanged */
                        break;
                    }
                }
#endif
                fprintf(stderr, "WHPX-P0-DIAG: memexit reason=0x%x ec=0x%x syn=0x%08x gpa=0x%llx gva=0x%llx pc=0x%llx isv=%d wnr=%d sas=%d srt=%d sse=%d cm=%d vcpu=%d\n",
                        (unsigned)vcpu->exit_ctx.ExitReason,
                        (unsigned)syn_get_ec(p0syn), (unsigned)p0syn,
                        (unsigned long long)vcpu->exit_ctx.MemoryAccess.Gpa,
                        (unsigned long long)vcpu->exit_ctx.MemoryAccess.Gva,
                        (unsigned long long)vcpu->exit_ctx.MemoryAccess.Header.Pc,
                        (int)FIELD_EX32(p0syn, DABORT_ISS, ISV),
                        (int)FIELD_EX32(p0syn, DABORT_ISS, WNR),
                        (int)FIELD_EX32(p0syn, DABORT_ISS, SAS),
                        (int)FIELD_EX32(p0syn, DABORT_ISS, SRT),
                        (int)FIELD_EX32(p0syn, DABORT_ISS, SSE),
                        (int)FIELD_EX32(p0syn, DABORT_ISS, CM),
                        (int)cpu->cpu_index);
                fflush(stderr);
                abort();
            }
            advance_pc = true;

            if (vcpu->exit_ctx.MemoryAccess.Syndrome & BIT(8)) {
                error_report("WHPX: cached access to unmapped memory"
                "Pc = 0x%llx Gva = 0x%llx Gpa = 0x%llx",
                vcpu->exit_ctx.MemoryAccess.Header.Pc,
                vcpu->exit_ctx.MemoryAccess.Gpa,
                vcpu->exit_ctx.MemoryAccess.Gva);
                break;
            }

            ret = whpx_handle_mmio(cpu, &vcpu->exit_ctx.MemoryAccess);
            break;
        case WHvRunVpExitReasonCanceled:
            cpu->exception_index = EXCP_INTERRUPT;
            ret = 1;
            break;
        case WHvRunVpExitReasonArm64Reset:
            switch (vcpu->exit_ctx.Arm64Reset.ResetType) {
            case WHvArm64ResetTypePowerOff:
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
                break;
            case WHvArm64ResetTypeReboot:
                qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
                break;
            default:
                g_assert_not_reached();
            }
            bql_lock();
            if (arm_cpu->power_state != PSCI_OFF) {
                whpx_psci_cpu_off(arm_cpu);
            }
            /* Partition-wide reset, to reset state for reboots to succeed. */
            whp_dispatch.WHvResetPartition(whpx->partition);
            bql_unlock();
            break;
        case WHvRunVpExitReasonNone:
        case WHvRunVpExitReasonUnrecoverableException:
        case WHvRunVpExitReasonInvalidVpRegisterValue:
        case WHvRunVpExitReasonUnsupportedFeature:
        default:
            error_report("WHPX: Unexpected VP exit code 0x%08x",
                         vcpu->exit_ctx.ExitReason);
            whpx_get_registers(cpu, WHPX_LEVEL_FULL_STATE);
            bql_lock();
            qemu_system_guest_panicked(cpu_get_crash_info(cpu));
            bql_unlock();
            break;
        }
        if (advance_pc) {
            WHV_REGISTER_VALUE pc;

            whpx_flush_cpu_state(cpu);
            pc.Reg64 = vcpu->exit_ctx.MemoryAccess.Header.Pc + 4;
            whpx_set_reg(cpu, WHvArm64RegisterPc, pc);
        }
    } while (!ret);

    cpu_exec_end(cpu);

    bql_lock();
    current_cpu = cpu;

    if (--whpx->running_cpus == 0) {
        whpx_last_vcpu_stopping(cpu);
    }

    qatomic_set(&cpu->exit_request, false);

    return ret < 0;
}

static void clean_whv_register_value(WHV_REGISTER_VALUE *val)
{
    memset(val, 0, sizeof(WHV_REGISTER_VALUE));
}

void whpx_get_registers(CPUState *cpu, WHPXStateLevel level)
{
    ARMCPU *arm_cpu = ARM_CPU(cpu);
    CPUARMState *env = &arm_cpu->env;
    WHV_REGISTER_VALUE val;
    int i;

    for (i = 0; i < ARRAY_SIZE(whpx_reg_match); i++) {
        whpx_get_reg(cpu, whpx_reg_match[i].reg, &val);
        *(uint64_t *)((char *)env + whpx_reg_match[i].offset) = val.Reg64;
    }

    for (i = 0; i < ARRAY_SIZE(whpx_fpreg_match); i++) {
        whpx_get_reg(cpu, whpx_fpreg_match[i].reg, &val);
        memcpy((char *)env + whpx_fpreg_match[i].offset, &val, sizeof(val.Reg128));
    }

    whpx_get_reg(cpu, WHvArm64RegisterPc, &val);
    env->pc = val.Reg64;

    whpx_get_reg(cpu, WHvArm64RegisterFpcr, &val);
    vfp_set_fpcr(env, val.Reg32);

    whpx_get_reg(cpu, WHvArm64RegisterFpsr, &val);
    vfp_set_fpsr(env, val.Reg32);

    whpx_get_reg(cpu, WHvArm64RegisterPstate, &val);
    pstate_write(env, val.Reg32);

    for (i = 0; i < ARRAY_SIZE(whpx_sreg_match); i++) {
        if (whpx_sreg_match[i].cp_idx == -1) {
            continue;
        }

        if (whpx_sreg_match[i].global) {
            /* WHP disallows us from accessing global regs as a vCPU */
            whpx_get_global_reg(whpx_sreg_match[i].reg, &val);
        } else {
            whpx_get_reg(cpu, whpx_sreg_match[i].reg, &val);
        }
        arm_cpu->cpreg_values[whpx_sreg_match[i].cp_idx] = val.Reg64;
    }

    assert(write_list_to_cpustate(arm_cpu));
    aarch64_restore_sp(env, arm_current_el(env));
}

void whpx_set_registers(CPUState *cpu, WHPXStateLevel level)
{
    ARMCPU *arm_cpu = ARM_CPU(cpu);
    CPUARMState *env = &arm_cpu->env;
    WHV_REGISTER_VALUE val;
    clean_whv_register_value(&val);
    int i;

    assert(cpu_is_stopped(cpu) || qemu_cpu_is_self(cpu));

    for (i = 0; i < ARRAY_SIZE(whpx_reg_match); i++) {
        val.Reg64 = *(uint64_t *)((char *)env + whpx_reg_match[i].offset);
        whpx_set_reg(cpu, whpx_reg_match[i].reg, val);
    }

    for (i = 0; i < ARRAY_SIZE(whpx_fpreg_match); i++) {
        memcpy(&val.Reg128, (char *)env + whpx_fpreg_match[i].offset, sizeof(val.Reg128));
        whpx_set_reg(cpu, whpx_fpreg_match[i].reg, val);
    }

    clean_whv_register_value(&val);
    val.Reg64 = env->pc;
    whpx_set_reg(cpu, WHvArm64RegisterPc, val);

    clean_whv_register_value(&val);
    val.Reg32 = vfp_get_fpcr(env);
    whpx_set_reg(cpu, WHvArm64RegisterFpcr, val);
    val.Reg32 = vfp_get_fpsr(env);
    whpx_set_reg(cpu, WHvArm64RegisterFpsr, val);
    val.Reg32 = pstate_read(env);
    whpx_set_reg(cpu, WHvArm64RegisterPstate, val);

    aarch64_save_sp(env, arm_current_el(env));

    assert(write_cpustate_to_list(arm_cpu, false));

    /* Currently set global regs every time. */
    for (i = 0; i < ARRAY_SIZE(whpx_sreg_match); i++) {
        if (whpx_sreg_match[i].cp_idx == -1) {
            continue;
        }

        val.Reg64 = arm_cpu->cpreg_values[whpx_sreg_match[i].cp_idx];
        if (whpx_sreg_match[i].global) {
            /* WHP disallows us from accessing global regs as a vCPU */
            whpx_set_global_reg(whpx_sreg_match[i].reg, val);
        } else {
            whpx_set_reg(cpu, whpx_sreg_match[i].reg, val);
        }
    }

    if (level == WHPX_LEVEL_RESET_STATE) {
        /*
         * WHPX keeps the "vCPU is in a low-power wait" state (entered when the
         * guest executes WFI/WFE) in WHvRegisterInternalActivityState, and that
         * state is not affected by writing the architectural registers above.
         * If the guest happened to be idle when the reset was requested, the
         * vCPU would stay suspended forever.
         *
         * StartupSuspend is the bit WHP uses to hold a vCPU that has not been
         * started yet, and it is how secondary vCPUs are parked until PSCI
         * CPU_ON releases them.
         */
        WHV_REGISTER_NAME name = WHvRegisterInternalActivityState;
        bool powered_off = arm_cpu->power_state == PSCI_OFF;
        WHV_REGISTER_VALUE ia;
        HRESULT hr;

        clean_whv_register_value(&ia);
        hr = whp_dispatch.WHvGetVirtualProcessorRegisters(
            whpx_global.partition, cpu->cpu_index, &name, 1, &ia);
        if (SUCCEEDED(hr) &&
            (ia.InternalActivity.IdleSuspend ||
             ia.InternalActivity.HaltSuspend ||
             ia.InternalActivity.StartupSuspend != powered_off)) {
            ia.InternalActivity.IdleSuspend = 0;
            ia.InternalActivity.HaltSuspend = 0;
            ia.InternalActivity.StartupSuspend = powered_off;
            whpx_set_reg(cpu, WHvRegisterInternalActivityState, ia);
        }
    }
}

static uint32_t max_vcpu_index;

static void whpx_cpu_update_state(void *opaque, bool running, RunState state)
{
}

uint32_t whpx_arm_get_ipa_bit_size(void)
{
    WHV_CAPABILITY whpx_cap;
    UINT32 whpx_cap_size;
    HRESULT hr;
    hr = whp_dispatch.WHvGetCapability(
        WHvCapabilityCodePhysicalAddressWidth, &whpx_cap,
        sizeof(whpx_cap), &whpx_cap_size);
    if (FAILED(hr)) {
        error_report("WHPX: failed to get supported "
             "physical address width, hr=%08lx", hr);
    }

    /*
     * We clamp any IPA size we want to back the VM with to a valid PARange
     * value so the guest doesn't try and map memory outside of the valid range.
     * This logic just clamps the passed in IPA bit size to the first valid
     * PARange value <= to it.
     */
    return round_down_to_parange_bit_size(whpx_cap.PhysicalAddressWidth);
}

static void clamp_id_aa64mmfr0_parange_to_ipa_size(ARMISARegisters *isar)
{
    uint32_t ipa_size = whpx_arm_get_ipa_bit_size();
    uint64_t id_aa64mmfr0;

    /* Clamp down the PARange to the IPA size the kernel supports. */
    uint8_t index = round_down_to_parange_index(ipa_size);
    id_aa64mmfr0 = GET_IDREG(isar, ID_AA64MMFR0);
    id_aa64mmfr0 = (id_aa64mmfr0 & ~R_ID_AA64MMFR0_PARANGE_MASK) | index;
    SET_IDREG(isar, ID_AA64MMFR0, id_aa64mmfr0);
}

static uint64_t whpx_read_midr(void)
{
    HKEY key;
    uint64_t midr_el1;
    DWORD size = sizeof(midr_el1);
    const char *path = "Hardware\\Description\\System\\CentralProcessor\\0\\";
    assert(!RegOpenKeyExA(HKEY_LOCAL_MACHINE, path, 0, KEY_READ, &key));
    assert(!RegGetValueA(key, NULL, "CP 4000", RRF_RT_REG_QWORD, NULL, &midr_el1, &size));
    RegCloseKey(key);
    return midr_el1;
}

static bool whpx_arm_get_host_cpu_features(ARMHostCPUFeatures *ahcf)
{
    const struct isar_regs {
        WHV_REGISTER_NAME reg;
        uint64_t *val;
    } regs[] = {
        { WHvArm64RegisterIdAa64Pfr0El1, &ahcf->isar.idregs[ID_AA64PFR0_EL1_IDX] },
        { WHvArm64RegisterIdAa64Pfr1El1, &ahcf->isar.idregs[ID_AA64PFR1_EL1_IDX] },
        { WHvArm64RegisterIdAa64Dfr0El1, &ahcf->isar.idregs[ID_AA64DFR0_EL1_IDX] },
        { WHvArm64RegisterIdAa64Dfr1El1 , &ahcf->isar.idregs[ID_AA64DFR1_EL1_IDX] },
        { WHvArm64RegisterIdAa64Isar0El1, &ahcf->isar.idregs[ID_AA64ISAR0_EL1_IDX] },
        { WHvArm64RegisterIdAa64Isar1El1, &ahcf->isar.idregs[ID_AA64ISAR1_EL1_IDX] },
        { WHvArm64RegisterIdAa64Isar2El1, &ahcf->isar.idregs[ID_AA64ISAR2_EL1_IDX] },
        { WHvArm64RegisterIdAa64Mmfr0El1, &ahcf->isar.idregs[ID_AA64MMFR0_EL1_IDX] },
        { WHvArm64RegisterIdAa64Mmfr1El1, &ahcf->isar.idregs[ID_AA64MMFR1_EL1_IDX] },
        { WHvArm64RegisterIdAa64Mmfr2El1, &ahcf->isar.idregs[ID_AA64MMFR2_EL1_IDX] },
        { WHvArm64RegisterIdAa64Mmfr3El1, &ahcf->isar.idregs[ID_AA64MMFR3_EL1_IDX] }
    };

    int i;
    WHV_REGISTER_VALUE val;

    ahcf->dtb_compatible = "arm,armv8";
    ahcf->features = (1ULL << ARM_FEATURE_V8) |
                     (1ULL << ARM_FEATURE_NEON) |
                     (1ULL << ARM_FEATURE_AARCH64) |
                     (1ULL << ARM_FEATURE_PMU) |
                     (1ULL << ARM_FEATURE_GENERIC_TIMER);

    for (i = 0; i < ARRAY_SIZE(regs); i++) {
        clean_whv_register_value(&val);
        whpx_get_global_reg(regs[i].reg, &val);
        *regs[i].val = val.Reg64;
    }

    /*
     * MIDR_EL1 is not a global register on WHPX
     * As such, read the CPU0 from the registry to get a consistent value.
     * Otherwise, on heterogenous systems, you'll get variance between CPUs.
     */
    ahcf->midr = whpx_read_midr();

    clamp_id_aa64mmfr0_parange_to_ipa_size(&ahcf->isar);

    /*
     * Disable SVE, which is not supported by QEMU whpx yet.
     * Work needed for SVE support:
     * - SVE state save/restore
     * - any potentially needed VL management
     * Also disable SME at the same time.
     */
    SET_IDREG(&ahcf->isar, ID_AA64PFR0,
              GET_IDREG(&ahcf->isar, ID_AA64PFR0) & ~R_ID_AA64PFR0_SVE_MASK);

    SET_IDREG(&ahcf->isar, ID_AA64PFR1,
              GET_IDREG(&ahcf->isar, ID_AA64PFR1) & ~R_ID_AA64PFR1_SME_MASK);

    return true;
}

void whpx_arm_set_cpu_features_from_host(ARMCPU *cpu)
{
    if (!arm_host_cpu_features.dtb_compatible) {
        if (!whpx_enabled() ||
            !whpx_arm_get_host_cpu_features(&arm_host_cpu_features)) {
            /*
             * We can't report this error yet, so flag that we need to
             * in arm_cpu_realizefn().
             */
            error_setg(&cpu->host_cpu_probe_err,
                      "failed to retrieve host CPU features");
            return;
        }
    }

    cpu->dtb_compatible = arm_host_cpu_features.dtb_compatible;
    cpu->isar = arm_host_cpu_features.isar;
    cpu->env.features = arm_host_cpu_features.features;
    SET_IDREG(&cpu->isar, MIDR, arm_host_cpu_features.midr);
    cpu->reset_sctlr = arm_host_cpu_features.reset_sctlr;
}

int whpx_init_vcpu(CPUState *cpu)
{
    HRESULT hr;
    struct whpx_state *whpx = &whpx_global;
    ARMCPU *arm_cpu = ARM_CPU(cpu);
    CPUARMState *env = &arm_cpu->env;

    uint32_t sregs_match_len = ARRAY_SIZE(whpx_sreg_match);
    uint32_t sregs_cnt = 0;
    WHV_REGISTER_VALUE val;
    int i;

    hr = whp_dispatch.WHvCreateVirtualProcessor(
        whpx->partition, cpu->cpu_index, 0);
    if (FAILED(hr)) {
        error_report("WHPX: Failed to create a virtual processor,"
                     " hr=%08lx", hr);
        return -EINVAL;
    }

    /* Assumption that CNTFRQ_EL0 is the same between the VMM and the partition. */
    asm volatile("mrs %0, cntfrq_el0" : "=r"(arm_cpu->gt_cntfrq_hz));

    cpu->vcpu_dirty = true;
    cpu->accel = g_new0(AccelCPUState, 1);
    max_vcpu_index = MAX(max_vcpu_index, cpu->cpu_index);
    qemu_add_vm_change_state_handler(whpx_cpu_update_state, env);

    env->aarch64 = true;

    /* Allocate enough space for our sysreg sync */
    arm_cpu->cpreg_indexes = g_renew(uint64_t, arm_cpu->cpreg_indexes,
                                     sregs_match_len);
    arm_cpu->cpreg_values = g_renew(uint64_t, arm_cpu->cpreg_values,
                                    sregs_match_len);

    memset(arm_cpu->cpreg_values, 0, sregs_match_len * sizeof(uint64_t));

    /* Populate cp list for all known sysregs */
    for (i = 0; i < sregs_match_len; i++) {
        const ARMCPRegInfo *ri;
        uint32_t key = whpx_sreg_match[i].key;

        ri = get_arm_cp_reginfo(arm_cpu->cp_regs, key);
        if (ri) {
            assert(!(ri->type & (ARM_CP_NO_RAW | ARM_CP_CONST)));
            whpx_sreg_match[i].cp_idx = sregs_cnt;
            arm_cpu->cpreg_indexes[sregs_cnt++] = cpreg_to_kvm_id(key);
        } else {
            whpx_sreg_match[i].cp_idx = -1;
        }
    }
    arm_cpu->cpreg_array_len = sregs_cnt;

    assert(write_cpustate_to_list(arm_cpu, false));

    /* Set CP_NO_RAW system registers on init */
    val.Reg64 = GET_IDREG(&arm_cpu->isar, MIDR);
    whpx_set_reg(cpu, WHvArm64RegisterMidrEl1,
                              val);

    clean_whv_register_value(&val);

    val.Reg64 = GET_IDREG(&arm_cpu->isar, MPIDR);
    whpx_set_reg(cpu, WHvArm64RegisterMpidrEl1, val);

    clamp_id_aa64mmfr0_parange_to_ipa_size(&arm_cpu->isar);
    return 0;
}

void whpx_cpu_instance_init(CPUState *cs)
{
}

void whpx_arch_accel_class_init(ObjectClass *oc)
{
}

int whpx_accel_init(AccelState *as, MachineState *ms)
{
    struct whpx_state *whpx;
    int ret;
    HRESULT hr;
    WHV_CAPABILITY whpx_cap;
    UINT32 whpx_cap_size;
    WHV_PARTITION_PROPERTY prop;
    WHV_CAPABILITY_FEATURES features;
    WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS synthetic_features;
    MachineClass *mc = MACHINE_GET_CLASS(ms);
    int pa_range = 0;

    whpx = &whpx_global;
    /* on arm64 Windows Hypervisor Platform, vGICv3 always used */
    whpx_irqchip_in_kernel = true;

    if (!init_whp_dispatch()) {
        ret = -ENOSYS;
        goto error;
    }

    whpx->mem_quota = ms->ram_size;

    hr = whp_dispatch.WHvGetCapability(
        WHvCapabilityCodeHypervisorPresent, &whpx_cap,
        sizeof(whpx_cap), &whpx_cap_size);
    if (FAILED(hr) || !whpx_cap.HypervisorPresent) {
        error_report("WHPX: No accelerator found, hr=%08lx", hr);
        ret = -ENOSPC;
        goto error;
    }

    memset(&features, 0, sizeof(features));
    hr = whp_dispatch.WHvGetCapability(
        WHvCapabilityCodeFeatures, &features, sizeof(features), NULL);
    if (FAILED(hr)) {
        error_report("WHPX: Failed to query capabilities, hr=%08lx", hr);
        ret = -EINVAL;
        goto error;
    }

    if (!features.Arm64Support) {
        error_report("WHPX: host OS exposing pre-release WHPX implementation. "
            "Please update your operating system to at least build 26100.3915");
        ret = -EINVAL;
        goto error;
    }

    if (mc->get_physical_address_range) {
        pa_range = mc->get_physical_address_range(ms,
            whpx_arm_get_ipa_bit_size(), whpx_arm_get_ipa_bit_size());
        if (pa_range < 0) {
            return -EINVAL;
        }
    }

    hr = whp_dispatch.WHvCreatePartition(&whpx->partition);
    if (FAILED(hr)) {
        error_report("WHPX: Failed to create partition, hr=%08lx", hr);
        ret = -EINVAL;
        goto error;
    }

    memset(&prop, 0, sizeof(prop));
    prop.ProcessorCount = ms->smp.cpus;
    hr = whp_dispatch.WHvSetPartitionProperty(
        whpx->partition,
        WHvPartitionPropertyCodeProcessorCount,
        &prop,
        sizeof(prop));

    if (FAILED(hr)) {
        error_report("WHPX: Failed to set partition processor count to %u,"
                     " hr=%08lx", prop.ProcessorCount, hr);
        ret = -EINVAL;
        goto error;
    }

    if (!whpx->kernel_irqchip_allowed) {
        error_report("WHPX: on Arm, only kernel-irqchip=on is currently supported");
        ret = -EINVAL;
        goto error;
    }

    memset(&prop, 0, sizeof(prop));

    /*
     * The only currently supported configuration for the interrupt
     * controller is kernel-irqchip=on,gic-version=3, with the `virt`
     * machine.
     *
     * Initialising the vGIC here because it needs to be done prior to
     * WHvSetupPartition.
     */

    WHV_ARM64_IC_PARAMETERS ic_params = {
        .EmulationMode = WHvArm64IcEmulationModeGicV3,
        .GicV3Parameters = {
            .GicdBaseAddress = 0x08000000,
            .GitsTranslaterBaseAddress = 0x08080000,
            .GicLpiIntIdBits = 0,
            .GicPpiPerformanceMonitorsInterrupt = VIRTUAL_PMU_IRQ,
            .GicPpiOverflowInterruptFromCntv = ARCH_TIMER_VIRT_IRQ
        }
    };
    prop.Arm64IcParameters = ic_params;

    hr = whp_dispatch.WHvSetPartitionProperty(
            whpx->partition,
            WHvPartitionPropertyCodeArm64IcParameters,
            &prop,
            sizeof(prop));
    if (FAILED(hr)) {
        error_report("WHPX: Failed to enable GICv3 interrupt controller, hr=%08lx", hr);
        ret = -EINVAL;
        goto error;
    }

    /* Enable synthetic processor features */
    memset(&synthetic_features, 0, sizeof(WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS));
    synthetic_features.BanksCount = 1;

    synthetic_features.Bank0.HypervisorPresent = 1;
    synthetic_features.Bank0.Hv1 = 1;
    synthetic_features.Bank0.AccessVpRunTimeReg = 1;
    synthetic_features.Bank0.AccessPartitionReferenceCounter = 1;
    synthetic_features.Bank0.AccessPartitionReferenceTsc = 1;
    synthetic_features.Bank0.AccessHypercallRegs = 1;
    synthetic_features.Bank0.AccessVpIndex = 1;
    synthetic_features.Bank0.TbFlushHypercalls = 1;
    synthetic_features.Bank0.AccessSynicRegs = 1;
    synthetic_features.Bank0.AccessSyntheticTimerRegs = 1;
    synthetic_features.Bank0.AccessIntrCtrlRegs = 1;
    synthetic_features.Bank0.SyntheticClusterIpi = 1;
    synthetic_features.Bank0.DirectSyntheticTimers = 1;
    synthetic_features.Bank0.FastHypercallOutput = 1;
    synthetic_features.Bank0.AccessVpRegs = 1;
    synthetic_features.Bank0.SyncContext = 1;

    /*
     * On ARM64, have enlightenments off by default
     * as they're not needed for performance.
     */
    if (whpx->hyperv_enlightenments_required) {
        whpx->hyperv_enlightenments_enabled = true;
        hr = whp_dispatch.WHvSetPartitionProperty(
                whpx->partition,
                WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks,
                &synthetic_features,
                sizeof(WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS));
        if (FAILED(hr)) {
            error_report("WHPX: Failed to set synthetic features, hr=%08lx", hr);
            ret = -EINVAL;
            goto error;
        }
    }

    hr = whp_dispatch.WHvSetupPartition(whpx->partition);
    if (FAILED(hr)) {
        error_report("WHPX: Failed to setup partition, hr=%08lx", hr);
        ret = -EINVAL;
        goto error;
    }

    whpx_memory_init();

    return 0;

error:
    if (whpx->partition != NULL) {
        whp_dispatch.WHvDeletePartition(whpx->partition);
        whpx->partition = NULL;
    }

    return ret;
}
