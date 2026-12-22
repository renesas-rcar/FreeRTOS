/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: MIT
 *
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "gptp-timer/r_gptp.h"
#include "r_gptp_regs.h"
#include "state-manager/r_state_manager.h"
#include "state-manager/r_power_domain_id.h"
#include "logging_stack.h"

#define GPTP_NSEC_PER_SEC        (1000000000ULL)
#define GPTP_TIV_SUB_PART_BITS   (27u)                 /* PTPTIVCt.TIV: [31:27] ns, [26:0] sub-ns */
#define GPTP_CLK_HZ_MIN          (31250000u)           /* 5 bits [31:27] -> max < 32ns -> clock > 31250000Hz */
#define GPTP_TIMER_NUM           (PTP_TN)

typedef struct
{
    bool            opened;
    e_gptp_mode_t mode;
    uintptr_t       base;
} st_gptp_dev_t;

static st_gptp_dev_t s_gptp_dev[GPTP_INST_NUM][GPTP_TIMER_NUM];

static inline uint32_t  gptp_read32(uintptr_t addr);
static inline void      gptp_write32(uintptr_t addr, uint32_t val);

static uintptr_t        gptp_base_get(e_gptp_inst_t inst, e_gptp_access_t access);
static uint32_t         gptp_ipv_expected(e_gptp_inst_t inst);
static bool             gptp_timer_running(uintptr_t base, uint32_t timer);
static void             gptp_time_read(uintptr_t base, uint32_t timer, st_gptp_time_t *p_time);
static bool             gptp_power_domain_is_on(void);

e_gptp_err_t R_GPTP_Init(e_gptp_inst_t inst, uint32_t timer, const st_gptp_cfg_t *p_cfg)
{
    st_gptp_dev_t *p_dev;
    uintptr_t      base;
    uint32_t       tiv;

    /* Parameter check */
    if (((uint32_t)inst >= (uint32_t)GPTP_INST_NUM) || (timer >= GPTP_TIMER_NUM) || (p_cfg == NULL))
    {
        return GPTP_ERR_PARAM;
    }

    if ((p_cfg->access != GPTP_ACCESS_SECURE) && (p_cfg->access != GPTP_ACCESS_NONSECURE))
    {
        return GPTP_ERR_PARAM;
    }

    /* State check */
    p_dev = &s_gptp_dev[inst][timer];
    if (p_dev->opened == true)
    {
        return GPTP_ERR_STATE;
    }

    if (p_cfg->mode == GPTP_MODE_OWNER)
    {
        /* gPTP registers are not accessible while the power domain is OFF */
        if (gptp_power_domain_is_on() == false)
        {
            LogError(("gPTP: power domain is OFF, call R_GPTP_PowerDomainOn() first\r\n"));
            return GPTP_ERR_HW;
        }
    }
    
    /* Sanity check: expected IP at this base */
    base = gptp_base_get(inst, p_cfg->access);
    if (gptp_read32(base + PTPIPV) != gptp_ipv_expected(inst))
    {
        return GPTP_ERR_HW;
    }
    
    /* Mode specific */
    if (p_cfg->mode == GPTP_MODE_ATTACH)
    {
        /* Check timer whether it is already running or not */
        if ((gptp_timer_running(base, timer) == false) || (gptp_read32(base + PTPTIVC(timer)) == 0u))
        {
            return GPTP_ERR_NOT_RUNNING;
        }
    }
    else if (p_cfg->mode == GPTP_MODE_OWNER)
    {
        if (p_cfg->clk_hz <= GPTP_CLK_HZ_MIN)
        {
            return GPTP_ERR_PARAM;
        }

        /* Do not take over a timer already started by another owner */
        if (gptp_timer_running(base, timer) == true)
        {
            return GPTP_ERR_BUSY;
        }

        /* TIV = clk_period[ns] * 2^27 = (10^9 / clk_Hz) << 27 */
        tiv = (uint32_t)((GPTP_NSEC_PER_SEC << GPTP_TIV_SUB_PART_BITS) / (uint64_t)p_cfg->clk_hz);

        /* Increment value must be set BEFORE enable (reset value 0 -> timer would not advance) */
        gptp_write32(base + PTPTIVC(timer), tiv);
        if (gptp_read32(base + PTPTIVC(timer)) != tiv)
        {
            /* Write ignored (e.g. NS access not authorized). */
            return GPTP_ERR_HW;
        }

        gptp_write32(base + PTPTMEC, PTPTMEC_TE(timer));   /* write 1 to set, 0 has no effect */

        if (gptp_timer_running(base, timer) == false)
        {
            return GPTP_ERR_HW;
        }
    }
    else
    {
        return GPTP_ERR_PARAM;
    }
    
    p_dev->base   = base;
    p_dev->mode   = p_cfg->mode;
    p_dev->opened = true;
    return GPTP_OK;
}

e_gptp_err_t R_GPTP_GetTime(e_gptp_inst_t inst, uint32_t timer, st_gptp_time_t *p_time)
{
    st_gptp_dev_t *p_dev;

    if (((uint32_t)inst >= (uint32_t)GPTP_INST_NUM) || (timer >= GPTP_TIMER_NUM) || (p_time == NULL))
    {
        return GPTP_ERR_PARAM;
    }

    p_dev = &s_gptp_dev[inst][timer];
    if (p_dev->opened == false)
    {
        return GPTP_ERR_STATE;
    }

    /* Timer may be disabled by its owner after Init */
    if (gptp_timer_running(p_dev->base, timer) == false)
    {
        return GPTP_ERR_NOT_RUNNING;
    }

    /* Read current gPTP time */
    gptp_time_read(p_dev->base, timer, p_time);

    return GPTP_OK;
}

e_gptp_err_t R_GPTP_Deinit(e_gptp_inst_t inst, uint32_t timer)
{
    st_gptp_dev_t *p_dev;

    if (((uint32_t)inst >= (uint32_t)GPTP_INST_NUM) || (timer >= GPTP_TIMER_NUM))
    {
        return GPTP_ERR_PARAM;
    }

    p_dev = &s_gptp_dev[inst][timer];
    if (p_dev->opened == false)
    {
        return GPTP_ERR_STATE;
    }

    /*
     * Stop the hardware timer only when this driver initialized
     * and enabled the timer.
     */
    if (p_dev->mode == GPTP_MODE_OWNER)
    {
        gptp_write32(p_dev->base + PTPTMDC, PTPTMDC_TD(timer));

        if (gptp_timer_running(p_dev->base, timer) == true)
        {
            return GPTP_ERR_HW;
        }
    }

    /* Release driver state */
    p_dev->opened = false;
    p_dev->base   = (uintptr_t)0u;

    return GPTP_OK;
}

e_gptp_err_t R_GPTP_PowerDomainOn(void)
{
    if (gptp_power_domain_is_on() == false)
    {
        if (R_StateManager_PowerOn(X5H_POWER_DOMAIN_ID_RSW) != 0)
        {
            LogError(("gPTP: failed to power on RSW domain\r\n"));
            return GPTP_ERR_HW;
        }
    }
    return GPTP_OK;
}

e_gptp_err_t R_GPTP_PowerDomainOff(void)
{
    if (R_StateManager_PowerOff(X5H_POWER_DOMAIN_ID_RSW) != 0)
    {
        LogError(("gPTP: failed to power off RSW domain\r\n"));
        return GPTP_ERR_HW;
    }
    return GPTP_OK;
}

static void gptp_time_read(uintptr_t base, uint32_t timer, st_gptp_time_t *p_time)
{
    uint32_t nsec;
    uint32_t sec_low;
    uint32_t sec_high;

    /* Read order is mandatory: reading PTPGPTPTM0 updates PTPGPTPTM1/PTPGPTPTM2 */
    nsec     = gptp_read32(base + PTPGPTPTM0(timer));
    sec_low  = gptp_read32(base + PTPGPTPTM1(timer));
    sec_high = gptp_read32(base + PTPGPTPTM2(timer));

    sec_high &= PTPGPTPTM2_GPTPP2_MASK;

    p_time->nsec = nsec & PTPGPTPTM0_GPTPP0_MASK;
    p_time->sec  = ((uint64_t)sec_high << 32u) | (uint64_t)sec_low;
}

static inline uint32_t gptp_read32(uintptr_t addr)
{
    return *(volatile const uint32_t *)addr;
}

static inline void gptp_write32(uintptr_t addr, uint32_t val)
{
    *(volatile uint32_t *)addr = val;
}

static uintptr_t gptp_base_get(e_gptp_inst_t inst, e_gptp_access_t access)
{
    uint32_t n;

    if (inst == GPTP_INST_RSW3)
    {
        return (access == GPTP_ACCESS_SECURE) ? GPTP_S_RSW3 : GPTP_NS_RSW3;
    }

    n = (uint32_t)inst - (uint32_t)GPTP_INST_TSNES0;
    return (access == GPTP_ACCESS_SECURE) ? GPTP_S_TSNES(n) : GPTP_NS_TSNES(n);
}

static uint32_t gptp_ipv_expected(e_gptp_inst_t inst)
{
    return (inst == GPTP_INST_TSNES0) ? PTPIPV_IPV_TSNES0 : PTPIPV_IPV_RSW3_TSNES;
}

static bool gptp_timer_running(uintptr_t base, uint32_t timer)
{
    if ((gptp_read32(base + PTPTMEC) & PTPTMEC_TE(timer)) != 0u)
    {
        return true;
    }
    return false;
}

static bool gptp_power_domain_is_on(void)
{
    e_power_state_t state;

    if (R_StateManager_Power_Get(X5H_POWER_DOMAIN_ID_RSW, &state) != 0)
    {
        LogError(("gPTP: cannot read RSW power domain state\r\n"));
        return false;
    }
    if (state == POWER_ON)
    {
        return true;
    }
    else
    {
        return false;
    }
}